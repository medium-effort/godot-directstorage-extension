// SPDX-FileCopyrightText: 2026 MediumEffort
// SPDX-License-Identifier: MPL-2.0

// Per-codec decode route switching: API validation, precedence, tier-aware
// defaults, loader fallback telemetry, and (on windowed D3D12) loader/prewarm
// destination routing.

#include "gdextest/assert.h"
#include "gdextest/registry.h"

#include "core/ds_context.h"
#include "core/ds_request.h"
#include "formats/ds_format_common.h"
#include "formats/dspkg_format.h"
#include "formats/dstex_format.h"
#include "integration/ds_preloader.h"
#include "integration/ds_resource_format_loader.h"
#include "integration/ds_texture_cache.h"

#include <godot_cpp/classes/dir_access.hpp>
#include <godot_cpp/classes/file_access.hpp>
#include <godot_cpp/classes/image.hpp>
#include <godot_cpp/classes/image_texture.hpp>
#include <godot_cpp/classes/os.hpp>
#include <godot_cpp/classes/project_settings.hpp>
#include <godot_cpp/classes/rendering_server.hpp>
#include <godot_cpp/classes/resource_format_loader.hpp>
#include <godot_cpp/classes/texture2d.hpp>
#include <godot_cpp/classes/texture2drd.hpp>
#include <godot_cpp/classes/time.hpp>
#include <godot_cpp/variant/dictionary.hpp>
#include <godot_cpp/variant/packed_byte_array.hpp>
#include <godot_cpp/variant/packed_string_array.hpp>
#include <godot_cpp/variant/string.hpp>
#include <godot_cpp/variant/variant.hpp>

#include "core/ds_request_budget.h"
#include <godot_cpp/classes/texture_layered.hpp>
#include <godot_cpp/variant/packed_int32_array.hpp>
#include <godot_cpp/variant/packed_int64_array.hpp>
#include <godot_cpp/variant/typed_array.hpp>

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace {

void remove_user_file(const char *p_path) {
	godot::ProjectSettings *ps = godot::ProjectSettings::get_singleton();
	if (ps != nullptr) {
		(void)godot::DirAccess::remove_absolute(ps->globalize_path(godot::String(p_path)));
	}
}

void remove_project_path(const godot::String &p_path) {
	godot::ProjectSettings *ps = godot::ProjectSettings::get_singleton();
	if (ps != nullptr) {
		(void)godot::DirAccess::remove_absolute(ps->globalize_path(p_path));
	}
}

godot::PackedByteArray make_compressible_payload(int p_width, int p_height) {
	const int64_t bytes = static_cast<int64_t>(p_width) * static_cast<int64_t>(p_height) * 4;
	godot::PackedByteArray data;
	data.resize(bytes);
	uint8_t *dst = data.ptrw();
	for (int y = 0; y < p_height; ++y) {
		for (int x = 0; x < p_width; ++x) {
			const int64_t off = (static_cast<int64_t>(y) * p_width + x) * 4;
			dst[off + 0] = static_cast<uint8_t>(((x / 8) * 17 + (y / 8) * 3) & 0xFF);
			dst[off + 1] = static_cast<uint8_t>(((y / 8) * 29) & 0xFF);
			dst[off + 2] = static_cast<uint8_t>((((x / 8) + (y / 8)) * 13) & 0xFF);
			dst[off + 3] = 255;
		}
	}
	return data;
}

bool write_dstex(const godot::String &p_path, int p_format) {
	godot::Ref<godot::DSTex> writer;
	writer.instantiate();
	if (writer.is_null() || !writer.is_valid()) {
		return false;
	}
	const godot::PackedByteArray data = make_compressible_payload(64, 64);
	if (writer->write_to_file(p_path, data, 64, 64, godot::Image::FORMAT_RGBA8, 1, 1,
				false, false, 0, 0, 0, 0, p_format) != godot::OK) {
		return false;
	}
	godot::Ref<godot::DSTex> reader;
	reader.instantiate();
	const godot::Dictionary header = reader->read_header(p_path);
	return !header.is_empty() &&
			static_cast<int>(header.get("compression_format", -1)) == p_format;
}

bool write_none_dstex(const godot::String &p_path) {
	return write_dstex(p_path, static_cast<int>(godot::DSCompressionFormat::NONE));
}

bool write_gdeflate_dstex(const godot::String &p_path) {
	return write_dstex(p_path, static_cast<int>(godot::DSCompressionFormat::GDEFLATE));
}

bool write_zstd_dstex(const godot::String &p_path) {
	const char *source_path = "user://gdextest_codec_route_zstd_source.dstex";
	remove_user_file(source_path);
	if (!write_dstex(godot::String(source_path), static_cast<int>(godot::DSCompressionFormat::NONE))) {
		return false;
	}
	godot::Ref<godot::DSTex> reader;
	reader.instantiate();
	const godot::PackedByteArray repacked = reader->repack_with_compression_to_buffer(
			godot::String(source_path), static_cast<int>(godot::DSCompressionFormat::ZSTD), 3, -1);
	remove_user_file(source_path);
	if (repacked.is_empty()) {
		return false;
	}
	godot::Ref<godot::FileAccess> out = godot::FileAccess::open(p_path, godot::FileAccess::WRITE);
	if (out.is_null() || !out->is_open()) {
		return false;
	}
	out->store_buffer(repacked);
	out->flush();
	out->seek_end(0);
	const bool ok = out->get_error() == godot::OK &&
			out->get_position() == static_cast<uint64_t>(repacked.size());
	out->close();
	if (!ok) {
		return false;
	}
	const godot::Dictionary header = reader->read_header(p_path);
	return !header.is_empty() &&
			static_cast<int>(header.get("compression_format", -1)) == static_cast<int>(godot::DSCompressionFormat::ZSTD);
}

bool stage_mixed_archive(const godot::String &p_gdeflate_src, const godot::String &p_zstd_src,
		const godot::String &p_gdeflate_virtual, const godot::String &p_zstd_virtual,
		const godot::String &p_archive_tmp) {
	remove_project_path(p_archive_tmp);
	godot::Ref<godot::DSTex> reader;
	reader.instantiate();
	const godot::Dictionary gdeflate_header = reader->read_header(p_gdeflate_src);
	const godot::Dictionary zstd_header = reader->read_header(p_zstd_src);
	if (gdeflate_header.is_empty() || zstd_header.is_empty()) {
		return false;
	}
	godot::Ref<godot::DSPkg> builder;
	builder.instantiate();
	if (builder.is_null() || builder->create(p_archive_tmp) != godot::OK ||
			builder->add_texture(p_gdeflate_virtual, p_gdeflate_src, gdeflate_header) != godot::OK ||
			builder->add_texture(p_zstd_virtual, p_zstd_src, zstd_header) != godot::OK ||
			builder->finalize() != godot::OK) {
		return false;
	}
	{
		godot::Ref<godot::DSPkg> verify;
		verify.instantiate();
		if (verify.is_null() || verify->open(p_archive_tmp) != godot::OK) {
			return false;
		}
		const godot::Dictionary g_info = verify->get_entry_info(p_gdeflate_virtual);
		const godot::Dictionary z_info = verify->get_entry_info(p_zstd_virtual);
		if (g_info.is_empty() || z_info.is_empty() ||
				static_cast<int>(g_info.get("compression_format", -1)) != static_cast<int>(godot::DSCompressionFormat::GDEFLATE) ||
				static_cast<int>(z_info.get("compression_format", -1)) != static_cast<int>(godot::DSCompressionFormat::ZSTD)) {
			return false;
		}
	}
	for (int attempt = 0; attempt < 2; ++attempt) {
		remove_project_path(godot::String("res://textures.dspkg"));
		(void)godot::DirAccess::copy_absolute(p_archive_tmp, godot::String("res://textures.dspkg"));
		godot::Ref<godot::DSPkg> staged;
		staged.instantiate();
		if (staged.is_null() || staged->open(godot::String("res://textures.dspkg")) != godot::OK) {
			if (attempt == 0) {
				godot::OS *os = godot::OS::get_singleton();
				if (os != nullptr) {
					os->delay_msec(500);
				}
			}
			continue;
		}
		const godot::Dictionary g_info = staged->get_entry_info(p_gdeflate_virtual);
		const godot::Dictionary z_info = staged->get_entry_info(p_zstd_virtual);
		if (!g_info.is_empty() && !z_info.is_empty() &&
				static_cast<int>(g_info.get("compression_format", -1)) == static_cast<int>(godot::DSCompressionFormat::GDEFLATE) &&
				static_cast<int>(z_info.get("compression_format", -1)) == static_cast<int>(godot::DSCompressionFormat::ZSTD)) {
			return true;
		}
		if (attempt == 0) {
			godot::OS *os = godot::OS::get_singleton();
			if (os != nullptr) {
				os->delay_msec(500);
			}
		}
	}
	return false;
}

int64_t loader_fallback_count(godot::DSContext *p_ds, const char *p_reason) {
	const godot::Dictionary stats = p_ds->get_loader_stats();
	const godot::Dictionary counts = stats.get("loader_cpu_fallbacks", godot::Dictionary());
	const godot::String key(p_reason);
	return counts.has(key) ? static_cast<int64_t>(counts[key]) : static_cast<int64_t>(0);
}

int64_t loader_gpu_load_count(godot::DSContext *p_ds) {
	const godot::Dictionary stats = p_ds->get_loader_stats();
	return static_cast<int64_t>(stats.get("loader_gpu_loads", int64_t(0)));
}

bool has_live_d3d12_render_device() {
	godot::RenderingServer *rs = godot::RenderingServer::get_singleton();
	return rs != nullptr && rs->get_rendering_device() != nullptr &&
			rs->is_on_render_thread() &&
			rs->get_current_rendering_driver_name().to_lower() == "d3d12";
}

bool drive_prewarm_to_settled(godot::DSContext *p_ds, godot::DSTextureCache *p_cache,
		uint64_t p_tag, uint64_t p_timeout_ms) {
	godot::OS *os = godot::OS::get_singleton();
	godot::Time *time = godot::Time::get_singleton();
	if (os == nullptr || time == nullptr) {
		return false;
	}
	const uint64_t deadline = time->get_ticks_msec() + p_timeout_ms;
	while (time->get_ticks_msec() < deadline) {
		p_cache->pump_gpu_prewarm();
		if (p_ds->has_stream_pending()) {
			p_ds->flush_stream_async();
		}
		p_ds->collect_completed_results();
		p_cache->poll_completed(p_tag, 0, 4000);
		if (p_ds->is_prewarm_complete(p_tag) &&
				p_cache->get_unbuilt_prewarm_count(p_tag) == 0) {
			return true;
		}
		os->delay_msec(10);
	}
	return p_ds->is_prewarm_complete(p_tag) &&
			p_cache->get_unbuilt_prewarm_count(p_tag) == 0;
}

} // namespace

GDEX_TEST_T(codec_route, api_validation_and_clear_round_trip, TAG_UNIT) {
	godot::DSContext *ds = godot::DSContext::get_singleton();
	GDEX_ASSERT_TRUE(ds != nullptr);
	ds->clear_codec_routes();
	ctx.add_teardown([ds]() { ds->clear_codec_routes(); });

	const int64_t ok = static_cast<int64_t>(godot::OK);
	const int64_t invalid = static_cast<int64_t>(godot::ERR_INVALID_PARAMETER);
	GDEX_EXPECT_EQ(static_cast<int64_t>(ds->set_codec_route(-1, godot::DSContext::CODEC_ROUTE_CPU)), invalid);
	GDEX_EXPECT_EQ(static_cast<int64_t>(ds->set_codec_route(99, godot::DSContext::CODEC_ROUTE_CPU)), invalid);
	GDEX_EXPECT_EQ(static_cast<int64_t>(ds->set_codec_route(godot::DSRequest::COMPRESSION_ZSTD, -1)), invalid);
	GDEX_EXPECT_EQ(static_cast<int64_t>(ds->set_codec_route(godot::DSRequest::COMPRESSION_ZSTD, 3)), invalid);
	GDEX_EXPECT_EQ(ds->get_codec_route(godot::DSRequest::COMPRESSION_ZSTD), static_cast<int>(godot::DSContext::CODEC_ROUTE_DEFAULT));
	GDEX_EXPECT_EQ(static_cast<int64_t>(ds->clear_codec_route(99)), invalid);

	GDEX_EXPECT_EQ(static_cast<int64_t>(ds->set_codec_route(godot::DSRequest::COMPRESSION_ZSTD, godot::DSContext::CODEC_ROUTE_CPU)), ok);
	GDEX_EXPECT_EQ(ds->get_codec_route(godot::DSRequest::COMPRESSION_ZSTD), static_cast<int>(godot::DSContext::CODEC_ROUTE_CPU));
	GDEX_EXPECT_EQ(static_cast<int64_t>(ds->set_codec_route(godot::DSRequest::COMPRESSION_GDEFLATE, godot::DSContext::CODEC_ROUTE_GPU)), ok);
	GDEX_EXPECT_EQ(ds->get_codec_route(godot::DSRequest::COMPRESSION_GDEFLATE), static_cast<int>(godot::DSContext::CODEC_ROUTE_GPU));
	GDEX_EXPECT_EQ(ds->get_codec_route(godot::DSRequest::COMPRESSION_NONE), static_cast<int>(godot::DSContext::CODEC_ROUTE_DEFAULT));
	GDEX_EXPECT_EQ(ds->get_codec_route(99), static_cast<int>(godot::DSContext::CODEC_ROUTE_DEFAULT));

	// Explicit DEFAULT is a real runtime value distinct from unset.
	GDEX_EXPECT_EQ(static_cast<int64_t>(ds->set_codec_route(godot::DSRequest::COMPRESSION_ZSTD, godot::DSContext::CODEC_ROUTE_DEFAULT)), ok);
	GDEX_EXPECT_EQ(ds->get_codec_route(godot::DSRequest::COMPRESSION_ZSTD), static_cast<int>(godot::DSContext::CODEC_ROUTE_DEFAULT));
	GDEX_EXPECT_EQ(ds->get_codec_route(godot::DSRequest::COMPRESSION_GDEFLATE), static_cast<int>(godot::DSContext::CODEC_ROUTE_GPU));

	// Single-slot clear preserves the other slots; clear all resets every slot.
	GDEX_EXPECT_EQ(static_cast<int64_t>(ds->clear_codec_route(godot::DSRequest::COMPRESSION_ZSTD)), ok);
	GDEX_EXPECT_EQ(ds->get_codec_route(godot::DSRequest::COMPRESSION_GDEFLATE), static_cast<int>(godot::DSContext::CODEC_ROUTE_GPU));
	ds->clear_codec_routes();
	GDEX_EXPECT_EQ(ds->get_codec_route(godot::DSRequest::COMPRESSION_ZSTD), static_cast<int>(godot::DSContext::CODEC_ROUTE_DEFAULT));
	GDEX_EXPECT_EQ(ds->get_codec_route(godot::DSRequest::COMPRESSION_GDEFLATE), static_cast<int>(godot::DSContext::CODEC_ROUTE_DEFAULT));
}

GDEX_TEST_T(codec_route, precedence_runtime_project_setting_default, TAG_INTEGRATION) {
	godot::DSContext *ds = godot::DSContext::get_singleton();
	if (ds == nullptr) {
		GDEX_SKIP("DSContext singleton unavailable.");
	}
	godot::ProjectSettings *ps = godot::ProjectSettings::get_singleton();
	GDEX_ASSERT_TRUE(ps != nullptr);
	const godot::String key_gdeflate("dsgd_extension/codec_route_gdeflate");
	const godot::String key_zstd("dsgd_extension/codec_route_zstd");
	const bool had_gdeflate = ps->has_setting(key_gdeflate);
	const godot::Variant prev_gdeflate = had_gdeflate ? ps->get_setting(key_gdeflate) : godot::Variant();
	const bool had_zstd = ps->has_setting(key_zstd);
	const godot::Variant prev_zstd = had_zstd ? ps->get_setting(key_zstd) : godot::Variant();
	const bool was_initialized = ds->is_initialized();
	ctx.add_teardown([ds, ps, key_gdeflate, key_zstd, had_gdeflate, prev_gdeflate, had_zstd, prev_zstd, was_initialized]() {
		if (ds->is_initialized()) {
			ds->shutdown_ds();
		}
		ds->clear_codec_routes();
		if (had_gdeflate) {
			ps->set_setting(key_gdeflate, prev_gdeflate);
		} else {
			ps->clear(key_gdeflate);
		}
		if (had_zstd) {
			ps->set_setting(key_zstd, prev_zstd);
		} else {
			ps->clear(key_zstd);
		}
		if (was_initialized) {
			(void)ds->initialize_ds();
		}
	});

	ds->clear_codec_routes();
	ps->set_setting(key_gdeflate, godot::String("cpu"));
	ps->set_setting(key_zstd, godot::String("cpu"));
	ds->shutdown_ds();
	GDEX_ASSERT_TRUE(ds->initialize_ds());

	GDEX_EXPECT_EQ(ds->get_codec_route(godot::DSRequest::COMPRESSION_GDEFLATE), static_cast<int>(godot::DSContext::CODEC_ROUTE_CPU));
	GDEX_EXPECT_EQ(ds->get_codec_route(godot::DSRequest::COMPRESSION_ZSTD), static_cast<int>(godot::DSContext::CODEC_ROUTE_CPU));

	// Runtime DEFAULT overrides the ProjectSetting rather than falling through.
	GDEX_EXPECT_EQ(static_cast<int64_t>(ds->set_codec_route(godot::DSRequest::COMPRESSION_ZSTD, godot::DSContext::CODEC_ROUTE_DEFAULT)), static_cast<int64_t>(godot::OK));
	GDEX_EXPECT_EQ(ds->get_codec_route(godot::DSRequest::COMPRESSION_ZSTD), static_cast<int>(godot::DSContext::CODEC_ROUTE_DEFAULT));

	// Clearing the single runtime slot restores the ProjectSetting value.
	GDEX_EXPECT_EQ(static_cast<int64_t>(ds->clear_codec_route(godot::DSRequest::COMPRESSION_ZSTD)), static_cast<int64_t>(godot::OK));
	GDEX_EXPECT_EQ(ds->get_codec_route(godot::DSRequest::COMPRESSION_ZSTD), static_cast<int>(godot::DSContext::CODEC_ROUTE_CPU));

	GDEX_EXPECT_EQ(static_cast<int64_t>(ds->set_codec_route(godot::DSRequest::COMPRESSION_GDEFLATE, godot::DSContext::CODEC_ROUTE_GPU)), static_cast<int64_t>(godot::OK));
	GDEX_EXPECT_EQ(ds->get_codec_route(godot::DSRequest::COMPRESSION_GDEFLATE), static_cast<int>(godot::DSContext::CODEC_ROUTE_GPU));
	ds->clear_codec_routes();
	GDEX_EXPECT_EQ(ds->get_codec_route(godot::DSRequest::COMPRESSION_GDEFLATE), static_cast<int>(godot::DSContext::CODEC_ROUTE_CPU));
	GDEX_EXPECT_EQ(ds->get_codec_route(godot::DSRequest::COMPRESSION_ZSTD), static_cast<int>(godot::DSContext::CODEC_ROUTE_CPU));
}

GDEX_TEST_T(codec_route, effective_route_contract, TAG_INTEGRATION) {
	godot::DSContext *ds = godot::DSContext::get_singleton();
	if (ds == nullptr) {
		GDEX_SKIP("DSContext singleton unavailable.");
	}
	if (!ds->is_initialized() && !ds->initialize_ds()) {
		GDEX_SKIP("DSContext backend unavailable (initialize_ds failed).");
	}
	const bool prev_prefer_gpu = ds->get_prefer_gpu();
	ctx.add_teardown([ds, prev_prefer_gpu]() {
		ds->clear_codec_routes();
		ds->set_prefer_gpu(prev_prefer_gpu);
	});
	ds->clear_codec_routes();
	ds->set_prefer_gpu(true);

	GDEX_EXPECT_EQ(ds->get_effective_codec_route(99), static_cast<int>(godot::DSContext::CODEC_ROUTE_DEFAULT));
	for (int format : { static_cast<int>(godot::DSRequest::COMPRESSION_NONE),
				 static_cast<int>(godot::DSRequest::COMPRESSION_GDEFLATE),
				 static_cast<int>(godot::DSRequest::COMPRESSION_ZSTD) }) {
		const int effective = ds->get_effective_codec_route(format);
		GDEX_EXPECT_TRUE(effective == static_cast<int>(godot::DSContext::CODEC_ROUTE_GPU) ||
				effective == static_cast<int>(godot::DSContext::CODEC_ROUTE_CPU));
		if (!ds->is_d3d12_backend()) {
			GDEX_EXPECT_EQ(effective, static_cast<int>(godot::DSContext::CODEC_ROUTE_CPU));
			GDEX_EXPECT_EQ(ds->resolve_codec_route_for_payload(format, true), static_cast<int>(godot::DSContext::CODEC_ROUTE_CPU));
			GDEX_EXPECT_EQ(ds->resolve_codec_route_for_payload(format, false), static_cast<int>(godot::DSContext::CODEC_ROUTE_CPU));
		}
	}
	GDEX_EXPECT_EQ(ds->resolve_codec_route_for_payload(godot::DSRequest::COMPRESSION_GDEFLATE, false), static_cast<int>(godot::DSContext::CODEC_ROUTE_CPU));
	GDEX_EXPECT_EQ(ds->resolve_codec_route_for_payload(godot::DSRequest::COMPRESSION_ZSTD, false), static_cast<int>(godot::DSContext::CODEC_ROUTE_CPU));

	ds->set_prefer_gpu(false);
	for (int format : { static_cast<int>(godot::DSRequest::COMPRESSION_NONE),
				 static_cast<int>(godot::DSRequest::COMPRESSION_GDEFLATE),
				 static_cast<int>(godot::DSRequest::COMPRESSION_ZSTD) }) {
		GDEX_EXPECT_EQ(ds->get_effective_codec_route(format), static_cast<int>(godot::DSContext::CODEC_ROUTE_CPU));
	}
	ds->set_prefer_gpu(true);

	// Capability report carries route/effective_route for each codec entry.
	ds->clear_codec_routes();
	GDEX_EXPECT_EQ(static_cast<int64_t>(ds->set_codec_route(godot::DSRequest::COMPRESSION_ZSTD, godot::DSContext::CODEC_ROUTE_GPU)), static_cast<int64_t>(godot::OK));
	const godot::Dictionary codecs = ds->get_capability_report().get("codecs", godot::Dictionary());
	GDEX_ASSERT_TRUE(codecs.has("gdeflate"));
	GDEX_ASSERT_TRUE(codecs.has("zstd"));
	const godot::Dictionary zstd_entry = codecs.get("zstd", godot::Dictionary());
	GDEX_EXPECT_EQ(static_cast<int64_t>(zstd_entry.get("route", -1)), static_cast<int64_t>(godot::DSContext::CODEC_ROUTE_GPU));
	GDEX_EXPECT_EQ(static_cast<int64_t>(zstd_entry.get("effective_route", -1)),
			static_cast<int64_t>(ds->get_effective_codec_route(godot::DSRequest::COMPRESSION_ZSTD)));
}

GDEX_TEST_T(codec_route, tier_aware_default_and_overrides_on_d3d12, TAG_INTEGRATION) {
	godot::DSContext *ds = godot::DSContext::get_singleton();
	if (ds == nullptr) {
		GDEX_SKIP("DSContext singleton unavailable.");
	}
	if (!ds->is_initialized() && !ds->initialize_ds()) {
		GDEX_SKIP("DSContext backend unavailable (initialize_ds failed).");
	}
	if (!ds->is_d3d12_backend()) {
		GDEX_SKIP("Tier-aware route assertions require a D3D12 backend.");
	}
#if !defined(DEBUG_ENABLED) && !defined(DEV_ENABLED)
	GDEX_SKIP("The Zstd tier override seam is compiled out of release builds.");
#else
	godot::ProjectSettings *ps = godot::ProjectSettings::get_singleton();
	GDEX_ASSERT_TRUE(ps != nullptr);
	const godot::String gate_key("dsgd_extension/use_gpu_zstd_decompression");
	const bool had_gate = ps->has_setting(gate_key);
	const godot::Variant prev_gate = had_gate ? ps->get_setting(gate_key) : godot::Variant();
	const bool prev_prefer = ds->get_prefer_gpu();
	const bool prev_disable = ds->get_disable_gpu_decompression();
	ctx.add_teardown([ds, ps, gate_key, had_gate, prev_gate, prev_prefer, prev_disable]() {
		ds->clear_codec_routes();
		ds->_debug_set_zstd_support_tier_override_for_testing(-1);
		ds->set_prefer_gpu(prev_prefer);
		ds->set_disable_gpu_decompression(prev_disable);
		if (had_gate) {
			ps->set_setting(gate_key, prev_gate);
		} else {
			ps->clear(gate_key);
		}
	});
	ds->clear_codec_routes();
	ds->set_prefer_gpu(true);
	ds->set_disable_gpu_decompression(false);
	ps->set_setting(gate_key, true);

	ds->_debug_set_zstd_support_tier_override_for_testing(2);
	GDEX_EXPECT_EQ(ds->get_compression_support_tier(godot::DSRequest::COMPRESSION_ZSTD), 2);
	if (!ds->is_gpu_route_available_for(godot::DSRequest::COMPRESSION_ZSTD)) {
		GDEX_SKIP("D3D12 host has no usable Zstd GPU route (queue family unavailable or disabled).");
	}

	// Default Tier 2 Zstd routes to the CPU-worker path; effective must be CPU.
	GDEX_EXPECT_EQ(ds->get_codec_route(godot::DSRequest::COMPRESSION_ZSTD), static_cast<int>(godot::DSContext::CODEC_ROUTE_DEFAULT));
	GDEX_EXPECT_EQ(ds->get_effective_codec_route(godot::DSRequest::COMPRESSION_ZSTD), static_cast<int>(godot::DSContext::CODEC_ROUTE_CPU));
	GDEX_EXPECT_EQ(ds->resolve_codec_route_for_payload(godot::DSRequest::COMPRESSION_ZSTD, true), static_cast<int>(godot::DSContext::CODEC_ROUTE_CPU));
	GDEX_EXPECT_EQ(ds->resolve_codec_route_for_payload(godot::DSRequest::COMPRESSION_ZSTD, false), static_cast<int>(godot::DSContext::CODEC_ROUTE_CPU));

	// Explicit GPU opts Tier 2 into the GPU shader fallback.
	GDEX_EXPECT_EQ(static_cast<int64_t>(ds->set_codec_route(godot::DSRequest::COMPRESSION_ZSTD, godot::DSContext::CODEC_ROUTE_GPU)), static_cast<int64_t>(godot::OK));
	GDEX_EXPECT_EQ(ds->get_effective_codec_route(godot::DSRequest::COMPRESSION_ZSTD), static_cast<int>(godot::DSContext::CODEC_ROUTE_GPU));
	GDEX_EXPECT_EQ(ds->resolve_codec_route_for_payload(godot::DSRequest::COMPRESSION_ZSTD, true), static_cast<int>(godot::DSContext::CODEC_ROUTE_GPU));
	GDEX_EXPECT_EQ(ds->resolve_codec_route_for_payload(godot::DSRequest::COMPRESSION_ZSTD, false), static_cast<int>(godot::DSContext::CODEC_ROUTE_CPU));
	const godot::Dictionary report = ds->get_capability_report();
	const godot::Dictionary codecs = report.get("codecs", godot::Dictionary());
	const godot::Dictionary zstd_report = codecs.get("zstd", godot::Dictionary());
	GDEX_EXPECT_EQ(static_cast<int64_t>(zstd_report.get("effective_route", -1)),
			static_cast<int64_t>(godot::DSContext::CODEC_ROUTE_GPU));

	// Explicit CPU is always CPU.
	GDEX_EXPECT_EQ(static_cast<int64_t>(ds->set_codec_route(godot::DSRequest::COMPRESSION_ZSTD, godot::DSContext::CODEC_ROUTE_CPU)), static_cast<int64_t>(godot::OK));
	GDEX_EXPECT_EQ(ds->get_effective_codec_route(godot::DSRequest::COMPRESSION_ZSTD), static_cast<int>(godot::DSContext::CODEC_ROUTE_CPU));
	GDEX_EXPECT_EQ(ds->resolve_codec_route_for_payload(godot::DSRequest::COMPRESSION_ZSTD, true), static_cast<int>(godot::DSContext::CODEC_ROUTE_CPU));

	// Tier 3 default promotes Zstd back to the GPU path.
	ds->clear_codec_routes();
	ds->_debug_set_zstd_support_tier_override_for_testing(3);
	GDEX_EXPECT_EQ(ds->get_compression_support_tier(godot::DSRequest::COMPRESSION_ZSTD), 3);
	GDEX_EXPECT_EQ(ds->get_effective_codec_route(godot::DSRequest::COMPRESSION_ZSTD), static_cast<int>(godot::DSContext::CODEC_ROUTE_GPU));
	GDEX_EXPECT_EQ(ds->resolve_codec_route_for_payload(godot::DSRequest::COMPRESSION_ZSTD, true), static_cast<int>(godot::DSContext::CODEC_ROUTE_DEFAULT));
	GDEX_EXPECT_EQ(ds->resolve_codec_route_for_payload(godot::DSRequest::COMPRESSION_ZSTD, false), static_cast<int>(godot::DSContext::CODEC_ROUTE_CPU));

	// prefer_gpu=false is a hard gate above explicit GPU.
	ds->set_prefer_gpu(false);
	GDEX_EXPECT_EQ(ds->get_effective_codec_route(godot::DSRequest::COMPRESSION_ZSTD), static_cast<int>(godot::DSContext::CODEC_ROUTE_CPU));
	ds->set_prefer_gpu(true);

	// GDeflate / NONE follow GPU availability under DEFAULT and respect explicit CPU.
	if (ds->is_gpu_route_available_for(godot::DSRequest::COMPRESSION_GDEFLATE)) {
		GDEX_EXPECT_EQ(ds->get_effective_codec_route(godot::DSRequest::COMPRESSION_GDEFLATE), static_cast<int>(godot::DSContext::CODEC_ROUTE_GPU));
		GDEX_EXPECT_EQ(ds->resolve_codec_route_for_payload(godot::DSRequest::COMPRESSION_GDEFLATE, true), static_cast<int>(godot::DSContext::CODEC_ROUTE_DEFAULT));
		GDEX_EXPECT_EQ(static_cast<int64_t>(ds->set_codec_route(godot::DSRequest::COMPRESSION_GDEFLATE, godot::DSContext::CODEC_ROUTE_CPU)), static_cast<int64_t>(godot::OK));
		GDEX_EXPECT_EQ(ds->get_effective_codec_route(godot::DSRequest::COMPRESSION_GDEFLATE), static_cast<int>(godot::DSContext::CODEC_ROUTE_CPU));
		ds->clear_codec_route(godot::DSRequest::COMPRESSION_GDEFLATE);
	}
	if (ds->is_gpu_route_available_for(godot::DSRequest::COMPRESSION_NONE)) {
		GDEX_EXPECT_EQ(ds->get_effective_codec_route(godot::DSRequest::COMPRESSION_NONE), static_cast<int>(godot::DSContext::CODEC_ROUTE_GPU));
		GDEX_EXPECT_EQ(ds->resolve_codec_route_for_payload(godot::DSRequest::COMPRESSION_NONE, true), static_cast<int>(godot::DSContext::CODEC_ROUTE_DEFAULT));
		GDEX_EXPECT_EQ(static_cast<int64_t>(ds->set_codec_route(godot::DSRequest::COMPRESSION_NONE, godot::DSContext::CODEC_ROUTE_CPU)), static_cast<int64_t>(godot::OK));
		GDEX_EXPECT_EQ(ds->get_effective_codec_route(godot::DSRequest::COMPRESSION_NONE), static_cast<int>(godot::DSContext::CODEC_ROUTE_CPU));
		GDEX_EXPECT_EQ(static_cast<int64_t>(ds->set_codec_route(godot::DSRequest::COMPRESSION_NONE, godot::DSContext::CODEC_ROUTE_GPU)), static_cast<int64_t>(godot::OK));
		GDEX_EXPECT_EQ(ds->resolve_codec_route_for_payload(godot::DSRequest::COMPRESSION_NONE, true), static_cast<int>(godot::DSContext::CODEC_ROUTE_GPU));
	}
#endif
}

GDEX_TEST_T(codec_route, loader_telemetry_orders_prefer_gpu_before_route, TAG_INTEGRATION) {
	godot::DSContext *ds = godot::DSContext::get_singleton();
	if (ds == nullptr) {
		GDEX_SKIP("DSContext singleton unavailable.");
	}
	if (!ds->is_initialized() && !ds->initialize_ds()) {
		GDEX_SKIP("DSContext backend unavailable (initialize_ds failed).");
	}
	if (!has_live_d3d12_render_device()) {
		GDEX_SKIP("Loader telemetry order case requires a live D3D12 RenderingDevice on the render thread.");
	}
	if (!ds->is_gpu_route_available_for(godot::DSRequest::COMPRESSION_NONE)) {
		GDEX_SKIP("GPU route unavailable on this host.");
	}
	const char *dstex_path = "user://gdextest_codec_route_telemetry.dstex";
	if (!write_none_dstex(godot::String(dstex_path))) {
		GDEX_ABORT_TEST("NONE DSTex fixture write failed");
	}
	godot::Ref<godot::DSResourceFormatLoader> loader;
	loader.instantiate();
	GDEX_ASSERT_TRUE(loader.is_valid());

	const bool prev_prefer = ds->get_prefer_gpu();
	const bool was_initialized = ds->is_initialized();
	ctx.add_teardown([ds, prev_prefer, dstex_path, was_initialized]() {
		ds->clear_codec_routes();
		ds->set_prefer_gpu(prev_prefer);
		if (ds->is_initialized()) {
			ds->shutdown_ds();
		}
		remove_user_file(dstex_path);
		if (was_initialized) {
			(void)ds->initialize_ds();
		}
	});
	ds->clear_codec_routes();
	ds->set_prefer_gpu(true);

	// Explicit CPU route records codec_route_cpu when prefer_gpu is true.
	const int64_t route_before = loader_fallback_count(ds, "codec_route_cpu");
	const int64_t prefer_before = loader_fallback_count(ds, "prefer_gpu_disabled");
	GDEX_EXPECT_EQ(static_cast<int64_t>(ds->set_codec_route(godot::DSRequest::COMPRESSION_NONE, godot::DSContext::CODEC_ROUTE_CPU)), static_cast<int64_t>(godot::OK));
	godot::Ref<godot::Texture2D> routed = loader->_load(godot::String(dstex_path), godot::String(""),
			false, godot::ResourceFormatLoader::CACHE_MODE_IGNORE);
	GDEX_ASSERT_TRUE(routed.is_valid());
	GDEX_EXPECT_EQ(loader_fallback_count(ds, "codec_route_cpu"), route_before + 1);
	GDEX_EXPECT_EQ(loader_fallback_count(ds, "prefer_gpu_disabled"), prefer_before);

	// prefer_gpu=false wins over the explicit CPU route in telemetry.
	const int64_t route_before_2 = loader_fallback_count(ds, "codec_route_cpu");
	const int64_t prefer_before_2 = loader_fallback_count(ds, "prefer_gpu_disabled");
	ds->set_prefer_gpu(false);
	godot::Ref<godot::Texture2D> preferred_cpu = loader->_load(godot::String(dstex_path), godot::String(""),
			false, godot::ResourceFormatLoader::CACHE_MODE_IGNORE);
	GDEX_ASSERT_TRUE(preferred_cpu.is_valid());
	GDEX_EXPECT_EQ(loader_fallback_count(ds, "prefer_gpu_disabled"), prefer_before_2 + 1);
	GDEX_EXPECT_EQ(loader_fallback_count(ds, "codec_route_cpu"), route_before_2);
	ds->set_prefer_gpu(true);
}

GDEX_TEST_T(codec_route, loader_routes_mixed_gdeflate_and_tier2_zstd, TAG_INTEGRATION) {
	godot::DSContext *ds = godot::DSContext::get_singleton();
	if (ds == nullptr) {
		GDEX_SKIP("DSContext singleton unavailable.");
	}
	if (!ds->is_initialized() && !ds->initialize_ds()) {
		GDEX_SKIP("DSContext backend unavailable (initialize_ds failed).");
	}
#if !defined(DSGD_ENABLE_ZSTD_COMPRESSOR) || (!defined(DEBUG_ENABLED) && !defined(DEV_ENABLED))
	GDEX_SKIP("Mixed loader route case requires the Zstd encoder and DEBUG/DEV seams.");
#else
	if (!has_live_d3d12_render_device()) {
		GDEX_SKIP("Mixed loader route case requires a live D3D12 RenderingDevice on the render thread.");
	}
	godot::ProjectSettings *ps = godot::ProjectSettings::get_singleton();
	GDEX_ASSERT_TRUE(ps != nullptr);
	const godot::String gate_key("dsgd_extension/use_gpu_zstd_decompression");
	const bool had_gate = ps->has_setting(gate_key);
	const godot::Variant prev_gate = had_gate ? ps->get_setting(gate_key) : godot::Variant();
	const bool prev_prefer = ds->get_prefer_gpu();
	const bool prev_disable = ds->get_disable_gpu_decompression();
	const bool was_initialized = ds->is_initialized();
	const char *gdeflate_path = "user://gdextest_codec_route_loader_gdeflate.dstex";
	const char *zstd_path = "user://gdextest_codec_route_loader_zstd.dstex";
	ctx.add_teardown([ds, ps, gate_key, had_gate, prev_gate, prev_prefer, prev_disable,
							 gdeflate_path, zstd_path, was_initialized]() {
		ds->clear_codec_routes();
		ds->_debug_set_zstd_support_tier_override_for_testing(-1);
		ds->set_prefer_gpu(prev_prefer);
		ds->set_disable_gpu_decompression(prev_disable);
		if (had_gate) {
			ps->set_setting(gate_key, prev_gate);
		} else {
			ps->clear(gate_key);
		}
		if (ds->is_initialized()) {
			ds->shutdown_ds();
		}
		remove_user_file(gdeflate_path);
		remove_user_file(zstd_path);
		if (was_initialized) {
			(void)ds->initialize_ds();
		}
	});
	ds->clear_codec_routes();
	ds->set_prefer_gpu(true);
	ds->set_disable_gpu_decompression(false);
	ps->set_setting(gate_key, true);
	ds->_debug_set_zstd_support_tier_override_for_testing(2);
	if (!ds->is_gpu_route_available_for(godot::DSRequest::COMPRESSION_GDEFLATE)) {
		GDEX_SKIP("GDeflate GPU route unavailable on this host.");
	}
	if (!ds->is_gpu_route_available_for(godot::DSRequest::COMPRESSION_ZSTD) || !ds->is_zstd_request_path_allowed()) {
		GDEX_SKIP("Zstd GPU route unavailable on this host.");
	}

	if (!write_gdeflate_dstex(godot::String(gdeflate_path)) ||
			!write_zstd_dstex(godot::String(zstd_path))) {
		GDEX_ABORT_TEST("codec route loader fixtures write failed");
	}
	godot::Ref<godot::DSResourceFormatLoader> loader;
	loader.instantiate();
	GDEX_ASSERT_TRUE(loader.is_valid());

	// Default: GDeflate takes GPU Texture2DRD, Tier-2 Zstd defaults to CPU ImageTexture.
	godot::Ref<godot::Texture2D> gdeflate_gpu = loader->_load(godot::String(gdeflate_path), godot::String(""),
			false, godot::ResourceFormatLoader::CACHE_MODE_IGNORE);
	GDEX_ASSERT_TRUE(gdeflate_gpu.is_valid());
	godot::Ref<godot::Texture2DRD> gdeflate_rd = gdeflate_gpu;
	GDEX_EXPECT_TRUE(gdeflate_rd.is_valid());

	const int64_t tier2_before = loader_fallback_count(ds, "zstd_tier2_cpu");
	godot::Ref<godot::Texture2D> zstd_cpu = loader->_load(godot::String(zstd_path), godot::String(""),
			false, godot::ResourceFormatLoader::CACHE_MODE_IGNORE);
	GDEX_ASSERT_TRUE(zstd_cpu.is_valid());
	godot::Ref<godot::Texture2DRD> zstd_rd = zstd_cpu;
	GDEX_EXPECT_FALSE(zstd_rd.is_valid());
	godot::Ref<godot::ImageTexture> zstd_img = zstd_cpu;
	GDEX_EXPECT_TRUE(zstd_img.is_valid());
	GDEX_EXPECT_EQ(loader_fallback_count(ds, "zstd_tier2_cpu"), tier2_before + 1);
	GDEX_EXPECT_TRUE(ds->is_zstd_request_path_allowed());

	// Explicit GPU opts Tier-2 Zstd back into Texture2DRD.
	GDEX_EXPECT_EQ(static_cast<int64_t>(ds->set_codec_route(godot::DSRequest::COMPRESSION_ZSTD, godot::DSContext::CODEC_ROUTE_GPU)), static_cast<int64_t>(godot::OK));
	const int64_t zstd_gpu_before = loader_gpu_load_count(ds);
	godot::Ref<godot::Texture2D> zstd_gpu = loader->_load(godot::String(zstd_path), godot::String(""),
			false, godot::ResourceFormatLoader::CACHE_MODE_IGNORE);
	GDEX_ASSERT_TRUE(zstd_gpu.is_valid());
	godot::Ref<godot::Texture2DRD> zstd_gpu_rd = zstd_gpu;
	GDEX_EXPECT_TRUE(zstd_gpu_rd.is_valid());
	GDEX_EXPECT_EQ(loader_gpu_load_count(ds), zstd_gpu_before + 1);

	// Explicit CPU routes GDeflate to ImageTexture and records codec_route_cpu.
	ds->clear_codec_routes();
	GDEX_EXPECT_EQ(static_cast<int64_t>(ds->set_codec_route(godot::DSRequest::COMPRESSION_GDEFLATE, godot::DSContext::CODEC_ROUTE_CPU)), static_cast<int64_t>(godot::OK));
	const int64_t route_cpu_before = loader_fallback_count(ds, "codec_route_cpu");
	godot::Ref<godot::Texture2D> gdeflate_cpu = loader->_load(godot::String(gdeflate_path), godot::String(""),
			false, godot::ResourceFormatLoader::CACHE_MODE_IGNORE);
	GDEX_ASSERT_TRUE(gdeflate_cpu.is_valid());
	godot::Ref<godot::Texture2DRD> gdeflate_cpu_rd = gdeflate_cpu;
	GDEX_EXPECT_FALSE(gdeflate_cpu_rd.is_valid());
	GDEX_EXPECT_EQ(loader_fallback_count(ds, "codec_route_cpu"), route_cpu_before + 1);
#endif
}

GDEX_TEST_T(codec_route, prewarm_routes_mixed_payloads, TAG_INTEGRATION) {
	godot::DSContext *ds = godot::DSContext::get_singleton();
	if (ds == nullptr) {
		GDEX_SKIP("DSContext singleton unavailable.");
	}
	if (!ds->is_initialized() && !ds->initialize_ds()) {
		GDEX_SKIP("DSContext backend unavailable (initialize_ds failed).");
	}
#if !defined(DSGD_ENABLE_ZSTD_COMPRESSOR) || (!defined(DEBUG_ENABLED) && !defined(DEV_ENABLED))
	GDEX_SKIP("Mixed prewarm route case requires the Zstd encoder and DEBUG/DEV seams.");
#else
	if (!has_live_d3d12_render_device() || !godot::DSPreloader::is_gpu_prewarm_available()) {
		GDEX_SKIP("Mixed prewarm route case requires a live D3D12 RenderingDevice and GPU prewarm.");
	}
	godot::ProjectSettings *ps = godot::ProjectSettings::get_singleton();
	GDEX_ASSERT_TRUE(ps != nullptr);
	const godot::String gate_key("dsgd_extension/use_gpu_zstd_decompression");
	const godot::String force_key("dsgd_extension/force_archive_resolution");
	const bool had_gate = ps->has_setting(gate_key);
	const godot::Variant prev_gate = had_gate ? ps->get_setting(gate_key) : godot::Variant();
	const bool had_force = ps->has_setting(force_key);
	const godot::Variant prev_force = had_force ? ps->get_setting(force_key) : godot::Variant();
	const bool prev_prefer = ds->get_prefer_gpu();
	const bool prev_disable = ds->get_disable_gpu_decompression();
	const bool was_initialized = ds->is_initialized();
	godot::DSTextureCache *cache = memnew(godot::DSTextureCache);
	GDEX_ASSERT_TRUE(cache != nullptr);
	cache->set_enabled(true);
	cache->clear();
	godot::DSPreloader::shutdown();
	const char *gdeflate_path = "user://gdextest_codec_route_prewarm_gdeflate.dstex";
	const char *zstd_path = "user://gdextest_codec_route_prewarm_zstd.dstex";
	const char *archive_tmp_path = "user://gdextest_codec_route_prewarm_mixed.dspkg";
	const godot::String gdeflate_virtual("res://gdextest_codec_route_prewarm_gdeflate.png");
	const godot::String zstd_virtual("res://gdextest_codec_route_prewarm_zstd.png");
	ctx.add_teardown([ds, ps, cache, gate_key, force_key, had_gate, prev_gate, had_force, prev_force,
							 prev_prefer, prev_disable, gdeflate_path, zstd_path, archive_tmp_path,
							 was_initialized]() {
		ds->clear_codec_routes();
		ds->_debug_set_zstd_support_tier_override_for_testing(-1);
		ds->set_prefer_gpu(prev_prefer);
		ds->set_disable_gpu_decompression(prev_disable);
		if (had_gate) {
			ps->set_setting(gate_key, prev_gate);
		} else {
			ps->clear(gate_key);
		}
		if (had_force) {
			ps->set_setting(force_key, prev_force);
		} else {
			ps->clear(force_key);
		}
		godot::DSPreloader::shutdown();
		cache->clear();
		memdelete(cache);
		if (ds->is_initialized()) {
			ds->shutdown_ds();
		}
		remove_project_path(godot::String("res://textures.dspkg"));
		remove_user_file(gdeflate_path);
		remove_user_file(zstd_path);
		remove_user_file(archive_tmp_path);
		if (was_initialized) {
			(void)ds->initialize_ds();
		}
	});
	ds->clear_codec_routes();
	ds->set_prefer_gpu(true);
	ds->set_disable_gpu_decompression(false);
	ps->set_setting(gate_key, true);
	ps->set_setting(force_key, true);
	ds->_debug_set_zstd_support_tier_override_for_testing(2);
	if (!ds->is_gpu_route_available_for(godot::DSRequest::COMPRESSION_GDEFLATE)) {
		GDEX_SKIP("GDeflate GPU route unavailable on this host.");
	}
	if (!ds->is_gpu_route_available_for(godot::DSRequest::COMPRESSION_ZSTD) || !ds->is_zstd_request_path_allowed()) {
		GDEX_SKIP("Zstd GPU route unavailable on this host.");
	}
	if (!write_gdeflate_dstex(godot::String(gdeflate_path)) ||
			!write_zstd_dstex(godot::String(zstd_path))) {
		GDEX_ABORT_TEST("codec route prewarm fixtures write failed");
	}
	godot::DSPreloader::shutdown();
	if (!stage_mixed_archive(godot::String(gdeflate_path), godot::String(zstd_path),
				gdeflate_virtual, zstd_virtual, godot::String(archive_tmp_path))) {
		GDEX_ABORT_TEST("codec route mixed archive staging failed");
	}

	godot::PackedStringArray paths;
	paths.push_back(gdeflate_virtual);
	paths.push_back(zstd_virtual);
	uint64_t active_tag = cache->prewarm_gpu_async(paths, 16, true, 0);
	GDEX_ASSERT_TRUE(active_tag != 0);
	ctx.add_teardown([ds, active_tag]() { ds->cancel_prewarm(active_tag); });
	if (!drive_prewarm_to_settled(ds, cache, active_tag, 20000)) {
		const godot::Vector2i progress = ds->get_prewarm_progress(active_tag);
		GDEX_FAIL(std::string("mixed prewarm did not settle (done=") +
				std::to_string(progress.x) + ", total=" + std::to_string(progress.y) + ").");
	}
	godot::Ref<godot::Texture2D> gdeflate_cached = cache->get_cached(gdeflate_virtual,
			godot::DSTextureCache::CACHE_MODE_REUSE);
	GDEX_ASSERT_TRUE(gdeflate_cached.is_valid());
	godot::Ref<godot::Texture2DRD> gdeflate_rd = gdeflate_cached;
	GDEX_EXPECT_TRUE(gdeflate_rd.is_valid());
	godot::Ref<godot::Texture2D> zstd_cached = cache->get_cached(zstd_virtual,
			godot::DSTextureCache::CACHE_MODE_REUSE);
	GDEX_ASSERT_TRUE(zstd_cached.is_valid());
	godot::Ref<godot::Texture2DRD> zstd_rd = zstd_cached;
	GDEX_EXPECT_FALSE(zstd_rd.is_valid());
	godot::Ref<godot::ImageTexture> zstd_img = zstd_cached;
	GDEX_EXPECT_TRUE(zstd_img.is_valid());
	GDEX_EXPECT_TRUE(ds->is_zstd_request_path_allowed());

	// Explicit GPU route opts Tier-2 Zstd prewarm into Texture2DRD.
	godot::DSPreloader::shutdown();
	cache->clear();
	GDEX_EXPECT_EQ(static_cast<int64_t>(ds->set_codec_route(godot::DSRequest::COMPRESSION_ZSTD, godot::DSContext::CODEC_ROUTE_GPU)), static_cast<int64_t>(godot::OK));
	godot::PackedStringArray zstd_only;
	zstd_only.push_back(zstd_virtual);
	active_tag = cache->prewarm_gpu_async(zstd_only, 16, true, 0);
	GDEX_ASSERT_TRUE(active_tag != 0);
	ctx.add_teardown([ds, active_tag]() { ds->cancel_prewarm(active_tag); });
	if (!drive_prewarm_to_settled(ds, cache, active_tag, 20000)) {
		const godot::Vector2i progress = ds->get_prewarm_progress(active_tag);
		GDEX_FAIL(std::string("explicit GPU Zstd prewarm did not settle (done=") +
				std::to_string(progress.x) + ", total=" + std::to_string(progress.y) + ").");
	}
	godot::Ref<godot::Texture2D> zstd_gpu_cached = cache->get_cached(zstd_virtual,
			godot::DSTextureCache::CACHE_MODE_REUSE);
	GDEX_ASSERT_TRUE(zstd_gpu_cached.is_valid());
	godot::Ref<godot::Texture2DRD> zstd_gpu_rd = zstd_gpu_cached;
	GDEX_EXPECT_TRUE(zstd_gpu_rd.is_valid());
#endif
}

GDEX_TEST_T(codec_route, prewarm_explicit_gpu_overrides_integrated_autotune, TAG_INTEGRATION) {
	godot::DSContext *ds = godot::DSContext::get_singleton();
	if (ds == nullptr) {
		GDEX_SKIP("DSContext singleton unavailable.");
	}
	if (!ds->is_initialized() && !ds->initialize_ds()) {
		GDEX_SKIP("DSContext backend unavailable (initialize_ds failed).");
	}
#if !defined(DEBUG_ENABLED) && !defined(DEV_ENABLED)
	GDEX_SKIP("Auto-tune route case requires DEBUG/DEV seams.");
#else
	if (!has_live_d3d12_render_device() || !godot::DSPreloader::is_gpu_prewarm_available()) {
		GDEX_SKIP("Auto-tune route case requires a live D3D12 RenderingDevice and GPU prewarm.");
	}
	if (!ds->is_integrated_gpu()) {
		GDEX_SKIP("Auto-tune route case requires an integrated/UMA GPU.");
	}
	godot::ProjectSettings *ps = godot::ProjectSettings::get_singleton();
	GDEX_ASSERT_TRUE(ps != nullptr);
	const godot::String gate_key("dsgd_extension/use_gpu_zstd_decompression");
	const bool had_gate = ps->has_setting(gate_key);
	const godot::Variant prev_gate = had_gate ? ps->get_setting(gate_key) : godot::Variant();
	const bool prev_prefer = ds->get_prefer_gpu();
	const bool prev_disable = ds->get_disable_gpu_decompression();
	const bool prev_autotune = ds->get_auto_tune_for_integrated_gpu();
	const bool was_initialized = ds->is_initialized();
	godot::DSTextureCache *cache = memnew(godot::DSTextureCache);
	GDEX_ASSERT_TRUE(cache != nullptr);
	cache->set_enabled(true);
	cache->clear();
	godot::DSPreloader::shutdown();
	const char *gdeflate_path = "user://gdextest_codec_route_prewarm_igpu.dstex";
	ctx.add_teardown([ds, ps, cache, gate_key, had_gate, prev_gate, prev_prefer, prev_disable, prev_autotune,
							 gdeflate_path, was_initialized]() {
		ds->clear_codec_routes();
		ds->set_prefer_gpu(prev_prefer);
		ds->set_disable_gpu_decompression(prev_disable);
		ds->set_auto_tune_for_integrated_gpu(prev_autotune);
		if (had_gate) {
			ps->set_setting(gate_key, prev_gate);
		} else {
			ps->clear(gate_key);
		}
		godot::DSPreloader::shutdown();
		cache->clear();
		memdelete(cache);
		if (ds->is_initialized()) {
			ds->shutdown_ds();
		}
		remove_user_file(gdeflate_path);
		if (was_initialized) {
			(void)ds->initialize_ds();
		}
	});
	ds->clear_codec_routes();
	ds->set_prefer_gpu(true);
	ds->set_disable_gpu_decompression(false);
	ds->set_auto_tune_for_integrated_gpu(true);
	ps->set_setting(gate_key, true);
	if (!ds->is_gpu_route_available_for(godot::DSRequest::COMPRESSION_GDEFLATE)) {
		GDEX_SKIP("GDeflate GPU route unavailable on this host.");
	}
	if (!write_gdeflate_dstex(godot::String(gdeflate_path))) {
		GDEX_ABORT_TEST("integrated auto-tune prewarm fixture write failed");
	}

	// DEFAULT + auto-tune: integrated/UMA GPU stays on the memory path.
	godot::PackedStringArray paths;
	paths.push_back(godot::String(gdeflate_path));
	uint64_t active_tag = cache->prewarm_gpu_async(paths, 16, true, 0);
	GDEX_ASSERT_TRUE(active_tag != 0);
	ctx.add_teardown([ds, active_tag]() { ds->cancel_prewarm(active_tag); });
	if (!drive_prewarm_to_settled(ds, cache, active_tag, 20000)) {
		GDEX_FAIL("integrated auto-tune default prewarm did not settle.");
	}
	godot::Ref<godot::Texture2D> tuned = cache->get_cached(godot::String(gdeflate_path),
			godot::DSTextureCache::CACHE_MODE_REUSE);
	GDEX_ASSERT_TRUE(tuned.is_valid());
	godot::Ref<godot::Texture2DRD> tuned_rd = tuned;
	GDEX_EXPECT_FALSE(tuned_rd.is_valid());

	// Explicit GPU overrides integrated auto-tune for the codec.
	godot::DSPreloader::shutdown();
	cache->clear();
	GDEX_EXPECT_EQ(static_cast<int64_t>(ds->set_codec_route(godot::DSRequest::COMPRESSION_GDEFLATE, godot::DSContext::CODEC_ROUTE_GPU)), static_cast<int64_t>(godot::OK));
	active_tag = cache->prewarm_gpu_async(paths, 16, true, 0);
	GDEX_ASSERT_TRUE(active_tag != 0);
	ctx.add_teardown([ds, active_tag]() { ds->cancel_prewarm(active_tag); });
	if (!drive_prewarm_to_settled(ds, cache, active_tag, 20000)) {
		GDEX_FAIL("integrated auto-tune explicit GPU prewarm did not settle.");
	}
	godot::Ref<godot::Texture2D> explicit_gpu = cache->get_cached(godot::String(gdeflate_path),
			godot::DSTextureCache::CACHE_MODE_REUSE);
	GDEX_ASSERT_TRUE(explicit_gpu.is_valid());
	godot::Ref<godot::Texture2DRD> explicit_rd = explicit_gpu;
	GDEX_EXPECT_TRUE(explicit_rd.is_valid());
#endif
}

GDEX_TEST_T(codec_route, prewarm_gpu_async_respects_context_prefer_gpu, TAG_INTEGRATION) {
	godot::DSContext *ds = godot::DSContext::get_singleton();
	if (ds == nullptr) {
		GDEX_SKIP("DSContext singleton unavailable.");
	}
	if (!ds->is_initialized() && !ds->initialize_ds()) {
		GDEX_SKIP("DSContext backend unavailable (initialize_ds failed).");
	}
	if (!has_live_d3d12_render_device() || !godot::DSPreloader::is_gpu_prewarm_available()) {
		GDEX_SKIP("prefer_gpu prewarm route case requires a live D3D12 RenderingDevice and GPU prewarm.");
	}
	if (!ds->is_gpu_route_available_for(godot::DSRequest::COMPRESSION_GDEFLATE)) {
		GDEX_SKIP("GDeflate GPU route unavailable on this host.");
	}
	const bool prev_prefer = ds->get_prefer_gpu();
	const bool prev_disable = ds->get_disable_gpu_decompression();
	const bool was_initialized = ds->is_initialized();
	godot::DSTextureCache *cache = memnew(godot::DSTextureCache);
	GDEX_ASSERT_TRUE(cache != nullptr);
	cache->set_enabled(true);
	cache->clear();
	godot::DSPreloader::shutdown();
	const char *gdeflate_path = "user://gdextest_codec_route_prefer_gpu_prewarm.dstex";
	ctx.add_teardown([ds, cache, prev_prefer, prev_disable, gdeflate_path, was_initialized]() {
		ds->clear_codec_routes();
		ds->set_prefer_gpu(prev_prefer);
		ds->set_disable_gpu_decompression(prev_disable);
		godot::DSPreloader::shutdown();
		cache->clear();
		memdelete(cache);
		if (ds->is_initialized()) {
			ds->shutdown_ds();
		}
		remove_user_file(gdeflate_path);
		if (was_initialized) {
			(void)ds->initialize_ds();
		}
	});
	ds->clear_codec_routes();
	ds->set_prefer_gpu(true);
	ds->set_disable_gpu_decompression(false);
	if (!write_gdeflate_dstex(godot::String(gdeflate_path))) {
		GDEX_ABORT_TEST("prefer_gpu prewarm fixture write failed");
	}
	GDEX_EXPECT_EQ(static_cast<int64_t>(ds->set_codec_route(godot::DSRequest::COMPRESSION_GDEFLATE, godot::DSContext::CODEC_ROUTE_GPU)), static_cast<int64_t>(godot::OK));
	godot::PackedStringArray paths;
	paths.push_back(godot::String(gdeflate_path));

	// Control: session preference true with an explicit GPU route builds a
	// GPU-resident texture from this fixture.
	uint64_t active_tag = cache->prewarm_gpu_async(paths, 16, true, 0);
	GDEX_ASSERT_TRUE(active_tag != 0);
	ctx.add_teardown([ds, active_tag]() { ds->cancel_prewarm(active_tag); });
	if (!drive_prewarm_to_settled(ds, cache, active_tag, 20000)) {
		GDEX_FAIL("prefer_gpu control prewarm did not settle.");
	}
	godot::Ref<godot::Texture2D> control = cache->get_cached(godot::String(gdeflate_path),
			godot::DSTextureCache::CACHE_MODE_REUSE);
	GDEX_ASSERT_TRUE(control.is_valid());
	godot::Ref<godot::Texture2DRD> control_rd = control;
	GDEX_EXPECT_TRUE(control_rd.is_valid());
	GDEX_EXPECT_EQ(ds->get_effective_codec_route(godot::DSRequest::COMPRESSION_GDEFLATE), static_cast<int>(godot::DSContext::CODEC_ROUTE_GPU));

	// Session preference false is a hard gate over the explicit GPU route and
	// over the caller's prefer_gpu=true default.
	godot::DSPreloader::shutdown();
	cache->clear();
	ds->set_prefer_gpu(false);
	GDEX_EXPECT_EQ(ds->get_effective_codec_route(godot::DSRequest::COMPRESSION_GDEFLATE), static_cast<int>(godot::DSContext::CODEC_ROUTE_CPU));
	GDEX_EXPECT_EQ(ds->resolve_codec_route_for_payload(godot::DSRequest::COMPRESSION_GDEFLATE, true), static_cast<int>(godot::DSContext::CODEC_ROUTE_CPU));
	active_tag = cache->prewarm_gpu_async(paths, 16, true, 0);
	GDEX_ASSERT_TRUE(active_tag != 0);
	ctx.add_teardown([ds, active_tag]() { ds->cancel_prewarm(active_tag); });
	if (!drive_prewarm_to_settled(ds, cache, active_tag, 20000)) {
		GDEX_FAIL("prefer_gpu-disabled prewarm did not settle.");
	}
	godot::Ref<godot::Texture2D> memory_tex = cache->get_cached(godot::String(gdeflate_path),
			godot::DSTextureCache::CACHE_MODE_REUSE);
	GDEX_ASSERT_TRUE(memory_tex.is_valid());
	godot::Ref<godot::Texture2DRD> memory_rd = memory_tex;
	GDEX_EXPECT_FALSE(memory_rd.is_valid());
	godot::Ref<godot::ImageTexture> memory_img = memory_tex;
	GDEX_EXPECT_TRUE(memory_img.is_valid());
}

namespace {

godot::PackedByteArray route_make_rgba8_chain(int p_width, int p_height, int p_mips, int p_salt) {
	godot::PackedByteArray data;
	int w = p_width;
	int h = p_height;
	for (int mip = 0; mip < p_mips; ++mip) {
		const int64_t old_size = data.size();
		const int64_t mip_bytes = static_cast<int64_t>(w) * static_cast<int64_t>(h) * 4;
		data.resize(old_size + mip_bytes);
		uint8_t *dst = data.ptrw() + old_size;
		for (int y = 0; y < h; ++y) {
			for (int x = 0; x < w; ++x) {
				uint8_t *px = dst + (static_cast<int64_t>(y) * w + x) * 4;
				px[0] = static_cast<uint8_t>((x * 3 + y * 7 + mip * 31 + p_salt * 17) & 0xFF);
				px[1] = static_cast<uint8_t>((x * 5 + y * 11 + mip * 13 + p_salt * 29) & 0xFF);
				px[2] = static_cast<uint8_t>((x * 13 + y * 17 + mip * 7 + p_salt * 41) & 0xFF);
				px[3] = 255;
			}
		}
		w = std::max(1, w / 2);
		h = std::max(1, h / 2);
	}
	return data;
}

bool route_write_chunked_dstex(const char *p_path, int p_width, int p_height, int p_mips,
		int p_chunk_kb, int p_compression_format, bool p_as_image = false) {
	godot::Ref<godot::DSTex> dstex;
	dstex.instantiate();
	if (dstex.is_null()) {
		return false;
	}
	const godot::PackedByteArray raw = route_make_rgba8_chain(p_width, p_height, p_mips, 3);
	return dstex->write_to_file(godot::String(p_path), raw, p_width, p_height,
			godot::Image::FORMAT_RGBA8, p_mips, 3, false, p_as_image, 0, 0, 0, p_chunk_kb,
			p_compression_format) == godot::OK;
}

bool route_write_layered_dstex(const char *p_path, int p_width, int p_height, int p_mips,
		int p_layers, int p_chunk_kb, int p_compression_format) {
	godot::Ref<godot::DSTex> dstex;
	dstex.instantiate();
	if (dstex.is_null()) {
		return false;
	}
	godot::TypedArray<godot::PackedByteArray> layers;
	for (int layer = 0; layer < p_layers; ++layer) {
		layers.push_back(route_make_rgba8_chain(p_width, p_height, p_mips, layer + 1));
	}
	return dstex->write_layered_to_file(godot::String(p_path), layers, p_width, p_height,
			godot::Image::FORMAT_RGBA8, p_mips, 3, false, false, p_chunk_kb,
			p_compression_format) == godot::OK;
}

bool route_read_header(const char *p_path, godot::Dictionary &r_header) {
	godot::Ref<godot::DSTex> dstex;
	dstex.instantiate();
	if (dstex.is_null()) {
		return false;
	}
	r_header = dstex->read_header(godot::String(p_path));
	return !r_header.is_empty();
}

int64_t route_total_requests(const godot::Dictionary &p_header) {
	const godot::PackedInt32Array counts = p_header.get("mip_chunk_counts", godot::PackedInt32Array());
	int64_t total = 0;
	for (int i = 0; i < counts.size(); ++i) {
		total += counts[i] > 1 ? static_cast<int64_t>(counts[i]) : 1;
	}
	return total;
}

bool route_image_matches_bytes(const godot::Ref<godot::Texture2D> &p_texture,
		const godot::PackedByteArray &p_expected, int p_width, int p_height,
		bool p_expect_mipmaps, std::string &r_detail) {
	godot::Ref<godot::ImageTexture> img_tex = p_texture;
	if (img_tex.is_null()) {
		r_detail = "result is not an ImageTexture";
		return false;
	}
	godot::Ref<godot::Image> image = img_tex->get_image();
	if (image.is_null() || image->is_empty()) {
		r_detail = "ImageTexture has no image";
		return false;
	}
	if (image->get_width() != p_width || image->get_height() != p_height) {
		r_detail = "dimensions " + std::to_string(image->get_width()) + "x" +
				std::to_string(image->get_height());
		return false;
	}
	if (image->has_mipmaps() != p_expect_mipmaps) {
		r_detail = std::string("has_mipmaps=") + (image->has_mipmaps() ? "true" : "false");
		return false;
	}
	const godot::PackedByteArray decoded = image->get_data();
	if (decoded.size() != p_expected.size()) {
		r_detail = "data size " + std::to_string(decoded.size()) + " vs expected " +
				std::to_string(p_expected.size());
		return false;
	}
	if (memcmp(decoded.ptr(), p_expected.ptr(), static_cast<size_t>(p_expected.size())) != 0) {
		r_detail = "decoded bytes differ";
		return false;
	}
	return true;
}

} // namespace

GDEX_TEST_T(codec_route, chunked_loader_cpu_routes_submit_destination_memory, TAG_INTEGRATION) {
#if !defined(DSGD_ENABLE_ZSTD_COMPRESSOR) || (!defined(DEBUG_ENABLED) && !defined(DEV_ENABLED))
	(void)ctx;
	GDEX_SKIP("CPU-route chunked loader case requires the Zstd encoder and DEBUG/DEV seams.");
#else
	godot::DSContext *ds = godot::DSContext::get_singleton();
	if (ds == nullptr) {
		GDEX_SKIP("DSContext singleton unavailable.");
	}
	if (!ds->is_initialized() && !ds->initialize_ds()) {
		GDEX_SKIP("DSContext backend unavailable (initialize_ds failed).");
	}
	ds->_debug_set_zstd_support_tier_override_for_testing(-1);
	const int live_zstd_tier = ds->get_zstd_support_tier();
	if (!ds->is_d3d12_backend() || ds->get_active_backend_name() != "Win32DirectStorage") {
		GDEX_SKIP("CPU-route chunked loader case requires Win32 DirectStorage on D3D12.");
	}
	if (!has_live_d3d12_render_device()) {
		GDEX_SKIP("CPU-route chunked loader case requires a live D3D12 RenderingDevice on the render thread.");
	}
	if (live_zstd_tier < 2) {
		GDEX_SKIP("CPU-route chunked loader case requires DirectStorage 1.4 Zstd queue support.");
	}
	godot::ProjectSettings *ps = godot::ProjectSettings::get_singleton();
	GDEX_ASSERT_TRUE(ps != nullptr);
	const godot::String gate_key("dsgd_extension/use_gpu_zstd_decompression");
	const bool had_gate = ps->has_setting(gate_key);
	const godot::Variant prev_gate = had_gate ? ps->get_setting(gate_key) : godot::Variant();
	const bool prev_prefer = ds->get_prefer_gpu();
	const bool prev_disable = ds->get_disable_gpu_decompression();
	const uint16_t prev_capacity = ds->get_queue_capacity();
	const bool was_initialized = ds->is_initialized();
	const char *zstd_path = "user://gdextest_codec_route_chunked_zstd.dstex";
	const char *gdef_path = "user://gdextest_codec_route_chunked_gdeflate.dstex";
	const char *wave_path = "user://gdextest_codec_route_chunked_wave.dstex";
	ctx.add_teardown([ds, ps, gate_key, had_gate, prev_gate, prev_prefer, prev_disable, prev_capacity,
							 was_initialized, zstd_path, gdef_path, wave_path]() {
		ds->clear_codec_routes();
		ds->_debug_set_zstd_support_tier_override_for_testing(-1);
		ds->_debug_set_zstd_request_path_disallowed_for_testing(false);
		ds->set_prefer_gpu(prev_prefer);
		ds->set_disable_gpu_decompression(prev_disable);
		ds->set_queue_capacity(prev_capacity);
		if (had_gate) {
			ps->set_setting(gate_key, prev_gate);
		} else {
			ps->clear(gate_key);
		}
		if (ds->is_initialized()) {
			ds->shutdown_ds();
		}
		remove_user_file(zstd_path);
		remove_user_file(gdef_path);
		remove_user_file(wave_path);
		if (was_initialized) {
			(void)ds->initialize_ds();
		}
	});

	const int kWidth = 256;
	const int kHeight = 512;
	const int kMips = 10;
	const godot::PackedByteArray source = route_make_rgba8_chain(kWidth, kHeight, kMips, 3);
	if (!route_write_chunked_dstex(zstd_path, kWidth, kHeight, kMips, 0,
				static_cast<int>(godot::DSCompressionFormat::ZSTD)) ||
			!route_write_chunked_dstex(gdef_path, kWidth, kHeight, kMips, 64,
					static_cast<int>(godot::DSCompressionFormat::GDEFLATE))) {
		GDEX_ABORT_TEST("chunked CPU-route fixtures write failed");
	}
	godot::Dictionary zstd_header;
	godot::Dictionary gdef_header;
	GDEX_ASSERT_TRUE(route_read_header(zstd_path, zstd_header));
	GDEX_ASSERT_TRUE(route_read_header(gdef_path, gdef_header));
	GDEX_EXPECT_TRUE(static_cast<bool>(zstd_header.get("chunked", false)));
	GDEX_EXPECT_EQ(static_cast<int64_t>(static_cast<int>(zstd_header.get("compression_format", 0))),
			static_cast<int64_t>(godot::DSCompressionFormat::ZSTD));
	GDEX_EXPECT_TRUE(static_cast<bool>(gdef_header.get("chunked", false)));
	GDEX_EXPECT_EQ(static_cast<int64_t>(static_cast<int>(gdef_header.get("compression_format", 0))),
			static_cast<int64_t>(godot::DSCompressionFormat::GDEFLATE));
	const int64_t expected_zstd = route_total_requests(zstd_header);
	const int64_t expected_gdef = route_total_requests(gdef_header);
	GDEX_EXPECT_GT(expected_zstd, static_cast<int64_t>(1));
	GDEX_EXPECT_GT(expected_gdef, static_cast<int64_t>(1));

	godot::Ref<godot::DSResourceFormatLoader> loader;
	loader.instantiate();
	GDEX_ASSERT_TRUE(loader.is_valid());

	// Tier-2 Zstd default submits each chunk through the DirectStorage CPU-worker path.
	ds->clear_codec_routes();
	ds->_debug_set_zstd_support_tier_override_for_testing(2);
	ds->_debug_set_zstd_request_path_disallowed_for_testing(false);
	ds->set_prefer_gpu(true);
	ds->set_disable_gpu_decompression(false);
	ps->set_setting(gate_key, true);
	const int64_t tier2_before = loader_fallback_count(ds, "zstd_tier2_cpu");
	ds->_debug_reset_zstd_enqueue_request_count_for_testing();
	ds->_debug_reset_memory_enqueue_request_count_for_testing();
	godot::Variant zstd_result = loader->_load(godot::String(zstd_path), godot::String(""), false,
			godot::ResourceFormatLoader::CACHE_MODE_IGNORE);
	godot::Ref<godot::Texture2D> zstd_tex(zstd_result);
	GDEX_ASSERT_TRUE(zstd_tex.is_valid());
	godot::Ref<godot::ImageTexture> zstd_img = zstd_tex;
	GDEX_EXPECT_TRUE(zstd_img.is_valid());
	godot::Ref<godot::Texture2DRD> zstd_rd = zstd_tex;
	GDEX_EXPECT_FALSE(zstd_rd.is_valid());
	GDEX_EXPECT_EQ(ds->_debug_zstd_enqueue_request_count_for_testing(), expected_zstd);
	GDEX_EXPECT_EQ(ds->_debug_memory_enqueue_request_count_for_testing(), expected_zstd);
	GDEX_EXPECT_EQ(ds->get_pending_request_count(), 0);
	GDEX_EXPECT_EQ(loader_fallback_count(ds, "zstd_tier2_cpu"), tier2_before + 1);
	std::string detail;
	if (!route_image_matches_bytes(zstd_tex, source, kWidth, kHeight, true, detail)) {
		GDEX_FAIL("chunked Zstd Tier-2 CPU route image mismatch: " + detail);
	}

	// Explicit CODEC_ROUTE_CPU on GDeflate submits memory requests without Zstd.
	ds->clear_codec_routes();
	ds->_debug_set_zstd_support_tier_override_for_testing(-1);
	GDEX_EXPECT_EQ(static_cast<int64_t>(ds->set_codec_route(godot::DSRequest::COMPRESSION_GDEFLATE, godot::DSContext::CODEC_ROUTE_CPU)),
			static_cast<int64_t>(godot::OK));
	const int64_t route_cpu_before = loader_fallback_count(ds, "codec_route_cpu");
	ds->_debug_reset_zstd_enqueue_request_count_for_testing();
	ds->_debug_reset_memory_enqueue_request_count_for_testing();
	godot::Variant gdef_result = loader->_load(godot::String(gdef_path), godot::String(""), false,
			godot::ResourceFormatLoader::CACHE_MODE_IGNORE);
	godot::Ref<godot::Texture2D> gdef_tex(gdef_result);
	GDEX_ASSERT_TRUE(gdef_tex.is_valid());
	godot::Ref<godot::ImageTexture> gdef_img = gdef_tex;
	GDEX_EXPECT_TRUE(gdef_img.is_valid());
	godot::Ref<godot::Texture2DRD> gdef_rd = gdef_tex;
	GDEX_EXPECT_FALSE(gdef_rd.is_valid());
	GDEX_EXPECT_EQ(ds->_debug_zstd_enqueue_request_count_for_testing(), static_cast<int64_t>(0));
	GDEX_EXPECT_EQ(ds->_debug_memory_enqueue_request_count_for_testing(), expected_gdef);
	GDEX_EXPECT_EQ(ds->get_pending_request_count(), 0);
	GDEX_EXPECT_EQ(loader_fallback_count(ds, "codec_route_cpu"), route_cpu_before + 1);
	if (!route_image_matches_bytes(gdef_tex, source, kWidth, kHeight, true, detail)) {
		GDEX_FAIL("chunked GDeflate explicit CPU route image mismatch: " + detail);
	}

	// Closed Zstd request gate still decodes locally with no DirectStorage submissions.
	ds->clear_codec_routes();
	ds->_debug_set_zstd_support_tier_override_for_testing(2);
	ds->_debug_set_zstd_request_path_disallowed_for_testing(true);
	ds->_debug_reset_zstd_enqueue_request_count_for_testing();
	ds->_debug_reset_memory_enqueue_request_count_for_testing();
	godot::Variant gated_result = loader->_load(godot::String(zstd_path), godot::String(""), false,
			godot::ResourceFormatLoader::CACHE_MODE_IGNORE);
	godot::Ref<godot::Texture2D> gated_tex(gated_result);
	GDEX_ASSERT_TRUE(gated_tex.is_valid());
	GDEX_EXPECT_EQ(ds->_debug_zstd_enqueue_request_count_for_testing(), static_cast<int64_t>(0));
	GDEX_EXPECT_EQ(ds->_debug_memory_enqueue_request_count_for_testing(), static_cast<int64_t>(0));
	GDEX_EXPECT_EQ(ds->get_pending_request_count(), 0);
	if (!route_image_matches_bytes(gated_tex, source, kWidth, kHeight, true, detail)) {
		GDEX_FAIL("chunked Zstd gate-closed fallback image mismatch: " + detail);
	}
	ds->_debug_set_zstd_request_path_disallowed_for_testing(false);

	// Wave batching: a request plan above the per-flush budget submits in multiple waves.
	const int kWaveWidth = 1024;
	const int kWaveHeight = 1024;
	const int kWaveMips = 11;
	const godot::PackedByteArray wave_source = route_make_rgba8_chain(kWaveWidth, kWaveHeight, kWaveMips, 3);
	if (!route_write_chunked_dstex(wave_path, kWaveWidth, kWaveHeight, kWaveMips, 64,
				static_cast<int>(godot::DSCompressionFormat::GDEFLATE))) {
		GDEX_ABORT_TEST("chunked wave-split fixture write failed");
	}
	godot::Dictionary wave_header;
	GDEX_ASSERT_TRUE(route_read_header(wave_path, wave_header));
	const int64_t expected_wave = route_total_requests(wave_header);
	GDEX_EXPECT_GT(expected_wave, static_cast<int64_t>(62));
	ds->set_queue_capacity(128);
	ds->clear_codec_routes();
	ds->_debug_set_zstd_support_tier_override_for_testing(-1);
	GDEX_EXPECT_EQ(static_cast<int64_t>(ds->set_codec_route(godot::DSRequest::COMPRESSION_GDEFLATE, godot::DSContext::CODEC_ROUTE_CPU)),
			static_cast<int64_t>(godot::OK));
	ds->_debug_reset_zstd_enqueue_request_count_for_testing();
	ds->_debug_reset_memory_enqueue_request_count_for_testing();
	godot::Variant wave_result = loader->_load(godot::String(wave_path), godot::String(""), false,
			godot::ResourceFormatLoader::CACHE_MODE_IGNORE);
	godot::Ref<godot::Texture2D> wave_tex(wave_result);
	GDEX_ASSERT_TRUE(wave_tex.is_valid());
	GDEX_EXPECT_EQ(ds->_debug_memory_enqueue_request_count_for_testing(), expected_wave);
	GDEX_EXPECT_EQ(ds->get_pending_request_count(), 0);
	if (!route_image_matches_bytes(wave_tex, wave_source, kWaveWidth, kWaveHeight, true, detail)) {
		GDEX_FAIL("chunked wave-split image mismatch: " + detail);
	}
	ds->set_queue_capacity(prev_capacity);
#endif
}

GDEX_TEST_T(codec_route, layered_loader_cpu_routes_submit_destination_memory, TAG_INTEGRATION) {
#if !defined(DSGD_ENABLE_ZSTD_COMPRESSOR) || (!defined(DEBUG_ENABLED) && !defined(DEV_ENABLED))
	(void)ctx;
	GDEX_SKIP("CPU-route layered loader case requires the Zstd encoder and DEBUG/DEV seams.");
#else
	godot::DSContext *ds = godot::DSContext::get_singleton();
	if (ds == nullptr) {
		GDEX_SKIP("DSContext singleton unavailable.");
	}
	if (!ds->is_initialized() && !ds->initialize_ds()) {
		GDEX_SKIP("DSContext backend unavailable (initialize_ds failed).");
	}
	ds->_debug_set_zstd_support_tier_override_for_testing(-1);
	const int live_zstd_tier = ds->get_zstd_support_tier();
	if (!ds->is_d3d12_backend() || ds->get_active_backend_name() != "Win32DirectStorage") {
		GDEX_SKIP("CPU-route layered loader case requires Win32 DirectStorage on D3D12.");
	}
	if (!has_live_d3d12_render_device()) {
		GDEX_SKIP("CPU-route layered loader case requires a live D3D12 RenderingDevice on the render thread.");
	}
	if (live_zstd_tier < 2) {
		GDEX_SKIP("CPU-route layered loader case requires DirectStorage 1.4 Zstd queue support.");
	}
	godot::ProjectSettings *ps = godot::ProjectSettings::get_singleton();
	GDEX_ASSERT_TRUE(ps != nullptr);
	const godot::String gate_key("dsgd_extension/use_gpu_zstd_decompression");
	const bool had_gate = ps->has_setting(gate_key);
	const godot::Variant prev_gate = had_gate ? ps->get_setting(gate_key) : godot::Variant();
	const bool prev_prefer = ds->get_prefer_gpu();
	const bool prev_disable = ds->get_disable_gpu_decompression();
	const uint16_t prev_capacity = ds->get_queue_capacity();
	const bool was_initialized = ds->is_initialized();
	const char *zstd_path = "user://gdextest_codec_route_layered_zstd.dstex";
	const char *gdef_path = "user://gdextest_codec_route_layered_gdeflate.dstex";
	const char *wave_path = "user://gdextest_codec_route_layered_wave.dstex";
	godot::Ref<godot::DSResourceFormatLoader> loader;
	loader.instantiate();
	GDEX_ASSERT_TRUE(loader.is_valid());
	ctx.add_teardown([ds, ps, loader, gate_key, had_gate, prev_gate, prev_prefer, prev_disable,
							 prev_capacity, was_initialized, zstd_path, gdef_path, wave_path]() {
		loader->_debug_set_layered_capture_for_testing(false);
		ds->clear_codec_routes();
		ds->_debug_set_zstd_support_tier_override_for_testing(-1);
		ds->_debug_set_zstd_request_path_disallowed_for_testing(false);
		ds->set_prefer_gpu(prev_prefer);
		ds->set_disable_gpu_decompression(prev_disable);
		ds->set_queue_capacity(prev_capacity);
		if (had_gate) {
			ps->set_setting(gate_key, prev_gate);
		} else {
			ps->clear(gate_key);
		}
		if (ds->is_initialized()) {
			ds->shutdown_ds();
		}
		remove_user_file(zstd_path);
		remove_user_file(gdef_path);
		remove_user_file(wave_path);
		if (was_initialized) {
			(void)ds->initialize_ds();
		}
	});
	loader->_debug_set_layered_capture_for_testing(true);

	const int kWidth = 256;
	const int kHeight = 512;
	const int kMips = 10;
	const int kLayers = 2;
	if (!route_write_layered_dstex(zstd_path, kWidth, kHeight, kMips, kLayers, 0,
				static_cast<int>(godot::DSCompressionFormat::ZSTD)) ||
			!route_write_layered_dstex(gdef_path, kWidth, kHeight, kMips, kLayers, 64,
					static_cast<int>(godot::DSCompressionFormat::GDEFLATE))) {
		GDEX_ABORT_TEST("layered CPU-route fixtures write failed");
	}
	godot::Dictionary zstd_header;
	godot::Dictionary gdef_header;
	GDEX_ASSERT_TRUE(route_read_header(zstd_path, zstd_header));
	GDEX_ASSERT_TRUE(route_read_header(gdef_path, gdef_header));
	GDEX_EXPECT_TRUE(static_cast<bool>(zstd_header.get("chunked", false)));
	GDEX_EXPECT_EQ(static_cast<int64_t>(static_cast<int>(zstd_header.get("compression_format", 0))),
			static_cast<int64_t>(godot::DSCompressionFormat::ZSTD));
	GDEX_EXPECT_TRUE(static_cast<bool>(gdef_header.get("chunked", false)));
	GDEX_EXPECT_EQ(static_cast<int64_t>(static_cast<int>(gdef_header.get("compression_format", 0))),
			static_cast<int64_t>(godot::DSCompressionFormat::GDEFLATE));
	const int64_t expected_zstd = route_total_requests(zstd_header);
	const int64_t expected_gdef = route_total_requests(gdef_header);
	GDEX_EXPECT_EQ(expected_zstd, static_cast<int64_t>(22));
	GDEX_EXPECT_GT(expected_gdef, static_cast<int64_t>(22));

	auto check_layers = [&](const godot::Ref<godot::TextureLayered> &p_layered, int p_width,
			int p_height, int p_mips, const char *p_case) -> bool {
		if (p_layered.is_null() || p_layered->is_class("Texture2DArrayRD")) {
			GDEX_FAIL(std::string(p_case) + ": expected CPU Texture2DArray");
		}
		if (p_layered->get_layers() != kLayers || p_layered->get_width() != p_width ||
				p_layered->get_height() != p_height) {
			GDEX_FAIL(std::string(p_case) + ": layered dimensions mismatch");
		}
		for (int layer = 0; layer < kLayers; ++layer) {
			const godot::PackedByteArray expected = route_make_rgba8_chain(p_width, p_height, p_mips, layer + 1);
			const godot::PackedByteArray actual = loader->_debug_layered_bytes_for_testing(layer);
			if (actual.size() != expected.size() ||
					memcmp(actual.ptr(), expected.ptr(), static_cast<size_t>(expected.size())) != 0) {
				GDEX_FAIL(std::string(p_case) + ": layer " + std::to_string(layer) + " bytes mismatch");
			}
		}
		return true;
	};

	// Tier-2 Zstd default submits layered subresource requests as memory requests.
	ds->clear_codec_routes();
	ds->_debug_set_zstd_support_tier_override_for_testing(2);
	ds->_debug_set_zstd_request_path_disallowed_for_testing(false);
	ds->set_prefer_gpu(true);
	ds->set_disable_gpu_decompression(false);
	ps->set_setting(gate_key, true);
	const int64_t tier2_before = loader_fallback_count(ds, "zstd_tier2_cpu");
	ds->_debug_reset_zstd_enqueue_request_count_for_testing();
	ds->_debug_reset_memory_enqueue_request_count_for_testing();
	godot::Variant zstd_result = loader->_load(godot::String(zstd_path), godot::String(""), false,
			godot::ResourceFormatLoader::CACHE_MODE_IGNORE);
	godot::Ref<godot::TextureLayered> zstd_layered(zstd_result);
	GDEX_ASSERT_TRUE(zstd_layered.is_valid());
	check_layers(zstd_layered, kWidth, kHeight, kMips, "layered Zstd Tier-2 CPU route");
	GDEX_EXPECT_EQ(ds->_debug_zstd_enqueue_request_count_for_testing(), expected_zstd);
	GDEX_EXPECT_EQ(ds->_debug_memory_enqueue_request_count_for_testing(), expected_zstd);
	GDEX_EXPECT_EQ(ds->get_pending_request_count(), 0);
	GDEX_EXPECT_EQ(loader_fallback_count(ds, "zstd_tier2_cpu"), tier2_before + 1);

	// Explicit CODEC_ROUTE_CPU on layered GDeflate submits memory requests without Zstd.
	ds->clear_codec_routes();
	ds->_debug_set_zstd_support_tier_override_for_testing(-1);
	GDEX_EXPECT_EQ(static_cast<int64_t>(ds->set_codec_route(godot::DSRequest::COMPRESSION_GDEFLATE, godot::DSContext::CODEC_ROUTE_CPU)),
			static_cast<int64_t>(godot::OK));
	const int64_t route_cpu_before = loader_fallback_count(ds, "codec_route_cpu");
	ds->_debug_reset_zstd_enqueue_request_count_for_testing();
	ds->_debug_reset_memory_enqueue_request_count_for_testing();
	godot::Variant gdef_result = loader->_load(godot::String(gdef_path), godot::String(""), false,
			godot::ResourceFormatLoader::CACHE_MODE_IGNORE);
	godot::Ref<godot::TextureLayered> gdef_layered(gdef_result);
	GDEX_ASSERT_TRUE(gdef_layered.is_valid());
	check_layers(gdef_layered, kWidth, kHeight, kMips, "layered GDeflate explicit CPU route");
	GDEX_EXPECT_EQ(ds->_debug_zstd_enqueue_request_count_for_testing(), static_cast<int64_t>(0));
	GDEX_EXPECT_EQ(ds->_debug_memory_enqueue_request_count_for_testing(), expected_gdef);
	GDEX_EXPECT_EQ(ds->get_pending_request_count(), 0);
	GDEX_EXPECT_EQ(loader_fallback_count(ds, "codec_route_cpu"), route_cpu_before + 1);

	// prefer_gpu=false keeps the CPU layered path and still uses memory requests.
	ds->clear_codec_routes();
	ds->_debug_set_zstd_support_tier_override_for_testing(2);
	ds->set_prefer_gpu(false);
	const int64_t prefer_before = loader_fallback_count(ds, "prefer_gpu_disabled");
	ds->_debug_reset_zstd_enqueue_request_count_for_testing();
	ds->_debug_reset_memory_enqueue_request_count_for_testing();
	godot::Variant prefer_result = loader->_load(godot::String(zstd_path), godot::String(""), false,
			godot::ResourceFormatLoader::CACHE_MODE_IGNORE);
	godot::Ref<godot::TextureLayered> prefer_layered(prefer_result);
	GDEX_ASSERT_TRUE(prefer_layered.is_valid());
	check_layers(prefer_layered, kWidth, kHeight, kMips, "layered Zstd prefer_gpu=false");
	GDEX_EXPECT_EQ(ds->_debug_zstd_enqueue_request_count_for_testing(), expected_zstd);
	GDEX_EXPECT_EQ(ds->_debug_memory_enqueue_request_count_for_testing(), expected_zstd);
	GDEX_EXPECT_EQ(ds->get_pending_request_count(), 0);
	GDEX_EXPECT_EQ(loader_fallback_count(ds, "prefer_gpu_disabled"), prefer_before + 1);
	ds->set_prefer_gpu(true);

	// Closed Zstd gate still decodes locally with no DirectStorage submissions.
	ds->clear_codec_routes();
	ds->_debug_set_zstd_support_tier_override_for_testing(2);
	ds->_debug_set_zstd_request_path_disallowed_for_testing(true);
	ds->_debug_reset_zstd_enqueue_request_count_for_testing();
	ds->_debug_reset_memory_enqueue_request_count_for_testing();
	godot::Variant gated_result = loader->_load(godot::String(zstd_path), godot::String(""), false,
			godot::ResourceFormatLoader::CACHE_MODE_IGNORE);
	godot::Ref<godot::TextureLayered> gated_layered(gated_result);
	GDEX_ASSERT_TRUE(gated_layered.is_valid());
	check_layers(gated_layered, kWidth, kHeight, kMips, "layered Zstd gate-closed fallback");
	GDEX_EXPECT_EQ(ds->_debug_zstd_enqueue_request_count_for_testing(), static_cast<int64_t>(0));
	GDEX_EXPECT_EQ(ds->_debug_memory_enqueue_request_count_for_testing(), static_cast<int64_t>(0));
	GDEX_EXPECT_EQ(ds->get_pending_request_count(), 0);
	ds->_debug_set_zstd_request_path_disallowed_for_testing(false);

	// Wave batching: a layer above the per-flush budget submits in multiple waves.
	const int kWaveWidth = 1024;
	const int kWaveHeight = 1024;
	const int kWaveMips = 11;
	if (!route_write_layered_dstex(wave_path, kWaveWidth, kWaveHeight, kWaveMips, kLayers, 64,
				static_cast<int>(godot::DSCompressionFormat::GDEFLATE))) {
		GDEX_ABORT_TEST("layered wave-split fixture write failed");
	}
	godot::Dictionary wave_header;
	GDEX_ASSERT_TRUE(route_read_header(wave_path, wave_header));
	const int64_t expected_wave = route_total_requests(wave_header);
	GDEX_EXPECT_GT(expected_wave, static_cast<int64_t>(124));
	ds->set_queue_capacity(128);
	ds->clear_codec_routes();
	ds->_debug_set_zstd_support_tier_override_for_testing(-1);
	GDEX_EXPECT_EQ(static_cast<int64_t>(ds->set_codec_route(godot::DSRequest::COMPRESSION_GDEFLATE, godot::DSContext::CODEC_ROUTE_CPU)),
			static_cast<int64_t>(godot::OK));
	ds->_debug_reset_zstd_enqueue_request_count_for_testing();
	ds->_debug_reset_memory_enqueue_request_count_for_testing();
	godot::Variant wave_result = loader->_load(godot::String(wave_path), godot::String(""), false,
			godot::ResourceFormatLoader::CACHE_MODE_IGNORE);
	godot::Ref<godot::TextureLayered> wave_layered(wave_result);
	GDEX_ASSERT_TRUE(wave_layered.is_valid());
	check_layers(wave_layered, kWaveWidth, kWaveHeight, kWaveMips, "layered wave-split");
	GDEX_EXPECT_EQ(ds->_debug_memory_enqueue_request_count_for_testing(), expected_wave);
	GDEX_EXPECT_EQ(ds->get_pending_request_count(), 0);
	ds->set_queue_capacity(prev_capacity);
#endif
}
