// tests/gpu_meta_command_tests.cpp
//
// Diagnostics for where DirectStorage's GPU decompression actually runs.
//
// Two layers are inspected:
//
// 1. IDStorageQueue2::GetCompressionSupport(format) is the authoritative answer.
//    GPU_OPTIMIZED means the runtime will call a driver meta-command;
//    GPU_FALLBACK means it will dispatch the built-in compute shader;
//    USES_COMPUTE_QUEUE / USES_COPY_QUEUE say which engine executes the work.
//    The same adapter can report different flags per codec, and that is exactly
//    what we see on the GTX 1050 Ti (GDeflate optimized, Zstd fallback).
//
// 2. ID3D12Device5::EnumerateMetaCommands exposes the driver's meta-command
//    catalog. A "Direct Storage" command is the hook the runtime uses for the
//    optimized path. Enumerating parameters shows whether the driver command is
//    codec-parameterised or single-codec; the flags from layer 1 remain the only
//    supported attribution of a codec to a path.
//
// Windowed D3D12 only; headless runs skip.

#include "gdextest/assert.h"
#include "gdextest/registry.h"

#ifdef _WIN32
#include "platform/win32/ds_win32_backend.h"
#endif

#include <cstdio>

GDEX_TEST_T(gpu_meta_command, enumerate_driver_meta_commands, TAG_INTEGRATION) {
#ifdef _WIN32
	(void)ctx;
	const godot::PackedStringArray commands =
			godot::Win32Backend::get_decompression_meta_commands();
	std::printf("[gpu_meta] count=%d\n", static_cast<int>(commands.size()));
	for (int i = 0; i < commands.size(); ++i) {
		std::printf("[gpu_meta] %s\n", commands[i].utf8().get_data());
	}

	const godot::PackedStringArray params =
			godot::Win32Backend::get_decompression_meta_command_parameters();
	for (int i = 0; i < params.size(); ++i) {
		std::printf("[gpu_meta_param] %s\n", params[i].utf8().get_data());
	}

	const godot::PackedStringArray support =
			godot::Win32Backend::probe_compression_support_matrix();
	for (int i = 0; i < support.size(); ++i) {
		std::printf("[gpu_support] %s\n", support[i].utf8().get_data());
	}

	const godot::PackedStringArray formats =
			godot::Win32Backend::probe_driver_decompression_formats();
	for (int i = 0; i < formats.size(); ++i) {
		std::printf("[gpu_meta_create] %s\n", formats[i].utf8().get_data());
	}
	std::fflush(stdout);
#else
	(void)ctx;
	GDEX_SKIP("Win32 D3D12 meta-command enumeration is Windows-only.");
#endif
}
