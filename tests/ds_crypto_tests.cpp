// tests/ds_crypto_tests.cpp
//
// DSCrypto is the installer's integrity primitive: NuGet publishes a SHA-512
// packageHash that Godot's HashingContext cannot compute. The known vector
// pins the backend (bcrypt on Windows) and the file path, so a broken chunk
// loop or a wrong algorithm is caught without a network download.

#include "gdextest/assert.h"
#include "gdextest/registry.h"
#include "gdextest/strings.h"

#include "core/ds_crypto.h"
#include "formats/dspkg_format.h"

#include <godot_cpp/classes/dir_access.hpp>
#include <godot_cpp/classes/file_access.hpp>
#include <godot_cpp/classes/project_settings.hpp>
#include <godot_cpp/variant/packed_byte_array.hpp>
#include <godot_cpp/variant/string.hpp>

#include <array>
#include <cstdint>
#include <string>

namespace {

#ifdef _WIN32
// SHA-512("abc"), FIPS 180-4 test vector.
const char *kAbcSha512Hex =
		"ddaf35a193617abacc417349ae20413112e6fa4e89a97ea20a9eeee64b55d39a"
		"2192992a274fc1a836ba3c23a3feebbd454d4423643ce80e2a9ac94fa54ca49f";
#endif

struct KeyScopeProbeState {
	bool seen = false;
	std::array<uint8_t, 32> bytes = {};
};

KeyScopeProbeState g_key_scope_probe_state;

// Runs under s_key_mutex at the erase point. Copy bytes only, no DSPkg calls.
void on_key_scope_node_erase(const uint8_t *p_bytes, size_t p_size) {
	g_key_scope_probe_state.seen = true;
	for (size_t i = 0; i < p_size && i < g_key_scope_probe_state.bytes.size(); ++i) {
		g_key_scope_probe_state.bytes[i] = p_bytes[i];
	}
}

bool all_zero(const std::array<uint8_t, 32> &p_bytes) {
	for (uint8_t byte : p_bytes) {
		if (byte != 0) return false;
	}
	return true;
}

std::string bytes_to_hex(const std::array<uint8_t, 32> &p_bytes) {
	static const char digits[] = "0123456789abcdef";
	std::string out;
	out.reserve(p_bytes.size() * 2);
	for (uint8_t byte : p_bytes) {
		out.push_back(digits[(byte >> 4) & 0x0F]);
		out.push_back(digits[byte & 0x0F]);
	}
	return out;
}

godot::PackedByteArray make_scope_key(uint8_t p_seed) {
	godot::PackedByteArray key;
	key.resize(32);
	for (int i = 0; i < 32; ++i) {
		key[i] = static_cast<uint8_t>((p_seed + i * 7) & 0xFF);
	}
	return key;
}

} // namespace

GDEX_TEST(crypto, sha512_file_matches_fips_vector) {
#ifdef _WIN32
	(void)ctx;
	const char *path = "user://gdextest_sha512_abc.bin";
	{
		godot::Ref<godot::FileAccess> file = godot::FileAccess::open(path, godot::FileAccess::WRITE);
		GDEX_ASSERT_TRUE(file.is_valid());
		file->store_string("abc");
	}

	const godot::PackedByteArray digest = godot::DSCrypto::sha512_file(path);
	GDEX_EXPECT_EQ(static_cast<int64_t>(digest.size()), static_cast<int64_t>(64));
	GDEX_EXPECT_EQ(::gdextest::to_std_string(digest.hex_encode()), std::string(kAbcSha512Hex));

	godot::ProjectSettings *settings = godot::ProjectSettings::get_singleton();
	if (settings != nullptr) {
		godot::DirAccess::remove_absolute(settings->globalize_path(path));
	}
#else
	(void)ctx;
	GDEX_SKIP("SHA-512 file hashing is Windows-only (bcrypt backend).");
#endif
}

GDEX_TEST_T(crypto, global_key_scope_wipes_saved_node_bytes, TAG_UNIT) {
	const godot::PackedByteArray outer_key = make_scope_key(1);
	const godot::PackedByteArray saved_key = make_scope_key(61);
	const godot::PackedByteArray control_key = make_scope_key(127);

	const int outer = godot::DSPkg::begin_global_key_scope(outer_key);
	GDEX_ASSERT_TRUE(outer != 0);
	ctx.add_teardown([outer]() {
		godot::DSPkg::_set_key_scope_node_probe_for_testing(nullptr);
		godot::DSPkg::end_global_key_scope(outer);
	});

	const int inner = godot::DSPkg::begin_global_key_scope(saved_key);
	GDEX_ASSERT_TRUE(inner != 0);

	g_key_scope_probe_state = KeyScopeProbeState();
	godot::DSPkg::_set_key_scope_node_probe_for_testing(&on_key_scope_node_erase);
	GDEX_EXPECT_TRUE(godot::DSPkg::end_global_key_scope(inner));
	godot::DSPkg::_set_key_scope_node_probe_for_testing(nullptr);

	GDEX_EXPECT_EQ(::gdextest::to_std_string(godot::DSPkg::get_global_encryption_key_id()),
			::gdextest::to_std_string(godot::DSPkg::compute_key_id(outer_key.hex_encode())));
	GDEX_EXPECT_TRUE(g_key_scope_probe_state.seen);
	if (!all_zero(g_key_scope_probe_state.bytes)) {
		GDEX_FAIL("saved scope node bytes were not wiped before erase: " + bytes_to_hex(g_key_scope_probe_state.bytes));
	}

	// Control of the same shape: a DEFAULT-saved node holds no secret bytes.
	godot::DSPkg::set_global_encryption_key("");
	const int control = godot::DSPkg::begin_global_key_scope(control_key);
	GDEX_ASSERT_TRUE(control != 0);
	g_key_scope_probe_state = KeyScopeProbeState();
	godot::DSPkg::_set_key_scope_node_probe_for_testing(&on_key_scope_node_erase);
	GDEX_EXPECT_TRUE(godot::DSPkg::end_global_key_scope(control));
	godot::DSPkg::_set_key_scope_node_probe_for_testing(nullptr);
	GDEX_EXPECT_TRUE(g_key_scope_probe_state.seen);
	GDEX_EXPECT_TRUE(all_zero(g_key_scope_probe_state.bytes));
}

GDEX_TEST_T(crypto, unended_key_scope_is_wiped_at_teardown, TAG_UNIT) {
	const godot::PackedByteArray outer_key = make_scope_key(1);
	const godot::PackedByteArray leaked_key = make_scope_key(61);
	const godot::PackedByteArray control_key = make_scope_key(127);

	const int outer = godot::DSPkg::begin_global_key_scope(outer_key);
	GDEX_ASSERT_TRUE(outer != 0);
	const int leaked = godot::DSPkg::begin_global_key_scope(leaked_key);
	GDEX_ASSERT_TRUE(leaked != 0);

	ctx.add_teardown([leaked, outer]() {
		godot::DSPkg::_set_key_scope_node_probe_for_testing(nullptr);
		godot::DSPkg::end_global_key_scope(leaked);
		godot::DSPkg::set_global_encryption_key("");
		godot::DSPkg::end_global_key_scope(outer);
	});

	g_key_scope_probe_state = KeyScopeProbeState();
	godot::DSPkg::_set_key_scope_node_probe_for_testing(&on_key_scope_node_erase);
	GDEX_EXPECT_EQ(godot::DSPkg::_wipe_key_scope_for_testing(leaked), 1);
	godot::DSPkg::_set_key_scope_node_probe_for_testing(nullptr);
	GDEX_EXPECT_TRUE(g_key_scope_probe_state.seen);
	if (!all_zero(g_key_scope_probe_state.bytes)) {
		GDEX_FAIL("un-ended scope node bytes were not wiped at teardown: " + bytes_to_hex(g_key_scope_probe_state.bytes));
	}

	// Control of the same shape: a DEFAULT-saved node holds no secret bytes.
	godot::DSPkg::set_global_encryption_key("");
	const int control = godot::DSPkg::begin_global_key_scope(control_key);
	GDEX_ASSERT_TRUE(control != 0);
	ctx.add_teardown([control]() {
		godot::DSPkg::_set_key_scope_node_probe_for_testing(nullptr);
		godot::DSPkg::end_global_key_scope(control);
	});
	g_key_scope_probe_state = KeyScopeProbeState();
	godot::DSPkg::_set_key_scope_node_probe_for_testing(&on_key_scope_node_erase);
	GDEX_EXPECT_EQ(godot::DSPkg::_wipe_key_scope_for_testing(control), 1);
	godot::DSPkg::_set_key_scope_node_probe_for_testing(nullptr);
	GDEX_EXPECT_TRUE(g_key_scope_probe_state.seen);
	GDEX_EXPECT_TRUE(all_zero(g_key_scope_probe_state.bytes));
}
