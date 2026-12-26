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

#include <cstdint>
#include <string>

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
