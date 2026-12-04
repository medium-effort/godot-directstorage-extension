extends RefCounted

const DemoLoadContext = preload("uid://7mpjd1eynhlt")

## Example 0: Synchronous ResourceLoader.load() (blocks main thread until finished).

static func run(ctx: DemoLoadContext, phase_label: String = "Vanilla Sync Load (blocking main thread)...", detail_label: String = "Reading .ctex scene...") -> void:
	ctx.loading_screen.set_phase(phase_label, 0.1, detail_label)

	var t0 := Time.get_ticks_usec()
	ctx.loaded_scene = ResourceLoader.load(
		ctx.scene_path, "PackedScene", ResourceLoader.CACHE_MODE_REUSE
	) as PackedScene
	ctx.prewarm_ms = ctx.record_sync_span(t0)
	ctx.loading_screen.set_phase("Instantiating...", 0.9, "Done reading")
