# SPDX-FileCopyrightText: 2026 MediumEffort
# SPDX-License-Identifier: MIT
#
# Licensed under the MIT License. See LICENSE-MIT in the repository/addon root.

class_name DSMountOptions
extends RefCounted

## Tuning for [method DSGD.mount_scene_async].
##
## A plain typed data bag: set the fields you care about and pass the object
## instead of seven positional arguments. [method DSGD.mount_scene_async] calls
## [method resolved] on entry, so mutating the object while a mount is in
## flight cannot change the mount that already started.
##
## The defaults reproduce the historical positional defaults exactly.

## Frame budget per mount tick, in microseconds. 0 = one unbounded tick.
var budget_usec: int = 4000

## Reveal branches progressively during attach instead of all at once.
## Only the sliced path acts on it; the synchronous fallback ignores it.
var staged_reveal: bool = false

## Maximum instantiate/attach recursion depth. Clamped to 1..32 on use.
var max_slice_depth: int = 4

## Branches revealed per tick. 0 = uncapped. Clamped to >= 0 on use.
var max_reveals_per_tick: int = 2

## Warm GPU pipeline permutations for the mounted scene before mounting.
var warm_pso: bool = false

## Make the mounted root [member SceneTree.current_scene] from its
## [signal Node.tree_entered] callback, before any [method Node._ready] runs.
## Requires the mount parent to be [member SceneTree.root]; with another parent
## the previous current scene is kept and a warning is logged.
var make_current: bool = false

## Free the previous [member SceneTree.current_scene] after the mounted root
## has become current. Requires [member make_current]; when [member make_current]
## is false the flag is ignored and a warning is logged. The previous scene is
## queued for deletion with [method Node.queue_free] at the end of the frame.
var free_previous_scene: bool = false

## Allow recursive parked-branch slicing through scripted container nodes.
## Off by default to preserve [code]@onready[/code] and child-dependent
## [method Node._ready] behavior; while off, a large scripted subtree attaches
## atomically in one call even on the sliced path. Set to [code]true[/code]
## only for scenes whose scripted containers do not assume children exist in
## [method Node._ready] or [code]@onready[/code]. The first split emits a
## once-per-process warning naming the container; scripts must guard child
## lookups or defer wiring until mounting completes, otherwise leave this
## disabled so scripted subtrees stay atomic.
var slice_scripted_containers: bool = false


## Returns an independent copy of these options.
func clone() -> DSMountOptions:
	var copy := DSMountOptions.new()
	copy.budget_usec = budget_usec
	copy.staged_reveal = staged_reveal
	copy.max_slice_depth = max_slice_depth
	copy.max_reveals_per_tick = max_reveals_per_tick
	copy.warm_pso = warm_pso
	copy.make_current = make_current
	copy.free_previous_scene = free_previous_scene
	copy.slice_scripted_containers = slice_scripted_containers
	return copy


## Returns an independent, clamped copy for a mount to read.
##
## Clamps [member budget_usec] and [member max_reveals_per_tick] to >= 0 and
## [member max_slice_depth] to 1..32, mirroring [DSSceneSlicer]'s setters.
func resolved() -> DSMountOptions:
	var resolved_options := clone()
	resolved_options.budget_usec = maxi(0, resolved_options.budget_usec)
	resolved_options.max_slice_depth = clampi(resolved_options.max_slice_depth, 1, 32)
	resolved_options.max_reveals_per_tick = maxi(0, resolved_options.max_reveals_per_tick)
	return resolved_options


## Returns a one-line summary for logs, traces, and benchmark reports.
func describe() -> String:
	return "budget_usec=%d staged_reveal=%s depth=%d reveals=%d warm_pso=%s make_current=%s free_previous_scene=%s slice_scripted_containers=%s" % [
		budget_usec,
		str(staged_reveal),
		max_slice_depth,
		max_reveals_per_tick,
		str(warm_pso),
		str(make_current),
		str(free_previous_scene),
		str(slice_scripted_containers),
	]
