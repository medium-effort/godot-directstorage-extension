extends Node

const FRAMES = preload("res://tests/unit/fixtures/dep_traversal/sprite_frames.tres")

# A commented preload must not be indexed as a dependency.
# const IGNORED = preload("res://tests/unit/fixtures/dep_traversal/ignored.png")
