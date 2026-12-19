// SPDX-FileCopyrightText: 2026 MediumEffort
// SPDX-License-Identifier: MPL-2.0
//
// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#ifndef DS_ZSTD_GATE_H
#define DS_ZSTD_GATE_H

namespace godot {

// Single source of truth for whether a ZSTD request may use the active
// backend's DirectStorage decode path. Non-Win32 backends (SoftwareFallback)
// decode Zstd through their own CPU request path, so they are always allowed.
// Win32DirectStorage requires:
//   - an active D3D12 backend,
//   - GPU decompression enabled,
//   - a GPU-capable Zstd queue tier (2 = shader fallback, 3 = optimized),
//   - dsgd_extension/use_gpu_zstd_decompression enabled (default true).
inline bool ds_zstd_request_path_allowed(bool p_is_win32_backend,
		bool p_is_d3d12_backend,
		bool p_gpu_decompression_enabled,
		int p_zstd_support_tier,
		bool p_use_gpu_zstd_decompression) {
	if (!p_is_win32_backend) {
		return true;
	}
	return p_is_d3d12_backend && p_gpu_decompression_enabled &&
			p_zstd_support_tier >= 2 && p_use_gpu_zstd_decompression;
}

} // namespace godot

#endif // DS_ZSTD_GATE_H
