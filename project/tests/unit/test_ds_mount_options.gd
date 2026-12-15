extends GutTest

## DSMountOptions is the typed replacement for mount_scene_async's positional
## tail: the defaults must match the historical values, and DSGD must resolve a
## clamped, detached snapshot before a mount starts.


func test_defaults_match_historical_positional_defaults() -> void:
	var options := DSMountOptions.new()
	assert_eq(options.budget_usec, 4000)
	assert_false(options.staged_reveal)
	assert_eq(options.max_slice_depth, 4)
	assert_eq(options.max_reveals_per_tick, 2)
	assert_false(options.warm_pso)
	assert_false(options.make_current)
	assert_false(options.free_previous_scene)
	assert_false(options.slice_scripted_containers)


func test_clone_is_independent() -> void:
	var options := DSMountOptions.new()
	options.budget_usec = 0
	options.make_current = true
	options.free_previous_scene = true
	options.slice_scripted_containers = true
	var copy := options.clone()
	assert_ne(copy, options)
	options.budget_usec = 9000
	options.make_current = false
	options.free_previous_scene = false
	options.slice_scripted_containers = false
	assert_eq(copy.budget_usec, 0)
	assert_true(copy.make_current)
	assert_true(copy.free_previous_scene)
	assert_true(copy.slice_scripted_containers)


func test_resolved_defaults_are_unchanged() -> void:
	var resolved: DSMountOptions = DSMountOptions.new().resolved()
	assert_eq(resolved.budget_usec, 4000)
	assert_eq(resolved.max_slice_depth, 4)
	assert_eq(resolved.max_reveals_per_tick, 2)
	assert_false(resolved.make_current)
	assert_false(resolved.free_previous_scene)
	assert_false(resolved.slice_scripted_containers)


func test_resolved_clamps_out_of_range_values() -> void:
	var options := DSMountOptions.new()
	options.budget_usec = -5
	options.max_slice_depth = 0
	options.max_reveals_per_tick = -3
	var resolved: DSMountOptions = options.resolved()
	assert_eq(resolved.budget_usec, 0)
	assert_eq(resolved.max_slice_depth, 1)
	assert_eq(resolved.max_reveals_per_tick, 0)

	options.max_slice_depth = 99
	resolved = options.resolved()
	assert_eq(resolved.max_slice_depth, 32)


func test_resolved_returns_detached_snapshot() -> void:
	var options := DSMountOptions.new()
	options.make_current = true
	options.free_previous_scene = true
	options.slice_scripted_containers = true
	var resolved: DSMountOptions = options.resolved()
	assert_ne(resolved, options)
	options.make_current = false
	options.free_previous_scene = false
	options.slice_scripted_containers = false
	assert_true(resolved.make_current)
	assert_true(resolved.free_previous_scene)
	assert_true(resolved.slice_scripted_containers)


func test_describe_reports_every_field() -> void:
	var options := DSMountOptions.new()
	options.make_current = true
	options.free_previous_scene = true
	options.slice_scripted_containers = true
	var text := options.describe()
	assert_string_contains(text, "budget_usec=4000")
	assert_string_contains(text, "depth=4")
	assert_string_contains(text, "make_current=true")
	assert_string_contains(text, "free_previous_scene=true")
	assert_string_contains(text, "slice_scripted_containers=true")
