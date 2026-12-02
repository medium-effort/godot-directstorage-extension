// DSContext binding for the runtime max_cpu_threads budget.
//
// Uses dynamic Object::call dispatch through the Engine singleton, so this TU
// does not link ds_context.cpp (same discipline as runtime_override_tests.cpp).
// No initialize_ds() cycle is needed: the budget is process-wide and computed
// at module init, independent of backend state.

#include "gdextest/assert.h"
#include "gdextest/engine.h"
#include "gdextest/registry.h"

#include <godot_cpp/classes/engine.hpp>
#include <godot_cpp/classes/object.hpp>
#include <godot_cpp/variant/string_name.hpp>
#include <godot_cpp/variant/variant.hpp>

#include <cstdint>
#include <string>

namespace {

godot::Object *require_cpu_budget_context(gdextest::TestContext &ctx) {
	(void)ctx;
	godot::Engine *engine = godot::Engine::get_singleton();
	godot::Object *obj = nullptr;
	if (engine != nullptr && engine->has_singleton(godot::StringName("DSContext"))) {
		obj = engine->get_singleton(godot::StringName("DSContext"));
	}
	if (obj == nullptr) {
		GDEX_SKIP(std::string("Engine singleton 'DSContext' absent: consumer_extension library is unset."));
	}
	return obj;
}

} // namespace

GDEX_TEST_T(cpu_budget_binding, set_get_and_reset_are_live, TAG_INTEGRATION) {
	godot::Object *ds = require_cpu_budget_context(ctx);
	const godot::StringName set_name("set_max_cpu_threads");
	const godot::StringName get_name("get_max_cpu_threads");
	const godot::StringName reset_name("reset_runtime_overrides");

	GDEX_ASSERT_TRUE(ds->has_method(set_name));
	GDEX_ASSERT_TRUE(ds->has_method(get_name));
	GDEX_ASSERT_TRUE(ds->has_method(reset_name));

	ds->call(reset_name);
	const int64_t before = static_cast<int64_t>(ds->call(get_name));
	ctx.add_teardown([ds, reset_name]() { ds->call(reset_name); });

	ds->call(set_name, godot::Variant(int64_t(1)));
	const int64_t after = static_cast<int64_t>(ds->call(get_name));
	GDEX_EXPECT_EQ(after, static_cast<int64_t>(1));
	GDEX_EXPECT_TRUE(after <= before);

	ds->call(reset_name);
	const int64_t restored = static_cast<int64_t>(ds->call(get_name));
	GDEX_EXPECT_EQ(restored, before);
}
