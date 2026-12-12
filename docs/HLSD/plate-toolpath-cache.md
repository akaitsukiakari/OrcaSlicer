# Plate toolpath cache

The Preview shows the G-code of one plate at a time through a single `libvgcode::Viewer`. Without the cache, every switch
to another plate converts that plate's `GCodeProcessorResult` into libvgcode vertices again and uploads them to the GPU,
which for a long multi-material plate is a noticeable pause. With the preference **Keep every plate's toolpaths loaded**
(`preview_keep_plate_toolpaths`, off by default) the toolpaths of plates not shown stay in memory, and switching back to
one of them only swaps them in.

## How it works

- `libvgcode::Viewer::stash_toolpaths()` moves everything `load()` filled (vertices, layers, ranges of the view, the
  per-vertex colors and the GPU buffers) into a `StashedToolpaths` and leaves the viewer empty as `reset()` does.
  `restore_toolpaths()` moves it back and redoes what `load()` derives from the current settings: the layer durations
  of the time mode, the travel and wipe radii, the full layer range, the colors, the color ranges and the enabled
  segments. The viewer's settings (view type, visibility, reduced detail, colors of roles and options) never move,
  so a plate comes back as a fresh load under the settings of the moment would show it.
- `GCodeViewer` keeps the stashes by `GCodeProcessorResult::id`. `GCodeViewer::reset()` stashes the toolpaths shown
  instead of freeing them, and `load_as_gcode()` restores the stash of the incoming result, if any, in place of
  `libvgcode::convert()` and `Viewer::load()`. Everything else `load_as_gcode()` computes from the result runs as before.
- Result ids come from a global counter that every G-code processing run advances, so a resliced plate has a new id and
  its old stash can never be shown. On each load the stashes of results that no plate holds a valid slice of are freed.
  Turning the preference off frees them all.

## Constraints

- Stashing, restoring and releasing touch GPU buffers, so they run where the viewer already makes OpenGL calls: in
  `reset()`, in `load_as_gcode()`, and from the preference change with the Preview canvas made current.
- Belt printers are left out: their converted geometry also depends on the designed/raw view toggle.
- The G-code viewer mode (a G-code file opened on its own) has only one result and does not use the cache.
- Memory is about 32 bytes of GPU memory and roughly 90 bytes of memory per move for each kept plate.
