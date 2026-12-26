# Architecture

Asciiscape renders a JSON wallpaper spec to ASCII on Wayland layer-shell surfaces, with a GTK 4 editor driving the same engine through a preview socket.

## Components

| Component | Role |
|---|---|
| `native/engine.c` | Wayland/EGL host, one `zwlr_layer_shell_v1` surface per output, main loop, preview and stats sockets, pause handling |
| `native/stack.c` | Stack spec parsing, module manifest loading, cell-grid pass pipeline, GL program cache |
| `native/spec.c` | Legacy single-shader spec parser (`shader`, `media`, `uniforms`) |
| `native/audio.c` | `parec` capture and FFT analysis of the default sink monitor |
| `native/presets.c` | Built-in presets: `fluid`, `flow`, `matrix`, `yin-yang` |
| `gui.py` | GTK 4 editor, config persistence, spec emission, preview client, user service unit generation |
| `preview.py` | Preview socket client (`frame ...` request, RGBA frame response) |
| `canvas_logic.py` | Millimetre canvas transform, hit-testing and drag math |
| `workspace_model.py` | GTK-free config normalization, manifest access, stack spec emission |
| `depth_ai.py`, `auto_depth.py` | Depth Anything V2 Small ONNX inference and background queue |
| `doctor.py` | Diagnostics report used by `asciiscape-doctor` and the editor |

## Engine loop and outputs

- The engine connects to the Wayland compositor and binds `wl_compositor` and `zwlr_layer_shell_v1`, both required, at the advertised version capped at what the engine supports, plus one `wl_output` per output at any advertised version (older versions use a fallback output name until the real one arrives). The optional `wp_viewporter`, `wp_fractional_scale_manager_v1`, `wp_cursor_shape_manager_v1` and `wl_seat` globals are bound when advertised and guarded when absent.
- Each output gets one layer surface with an EGL surface sized to its logical size times quality and fractional scale. Layers stay on the background layer and are not keyboard-interactive.
- Pointer input arrives through `wl_seat` only while the cursor is over an exposed layer surface. When a normal window is under the cursor, that window receives the pointer and parallax holds its last position; Wayland has no global pointer protocol.
- A single `poll()` loop serves Wayland events, the timer tick, stdin commands, the preview socket and the stats socket. Frames are paced by `wl_surface.frame` callbacks and the configured active/idle frame rates from `engine.json`.
- Outputs present with swap interval 0. This keeps the main loop non-blocking when a compositor withholds presentation feedback or frame callbacks for an occluded surface.
- Frame callbacks carry a generation counter; a callback from an older generation is ignored. If a callback stays pending past a timeout the output is marked starved, probes at a low rate, and recovers on the next current-generation callback or immediate redraw.
- `pause NAME...` on stdin or the preview socket pauses the listed outputs; an empty list resumes all. On Hyprland, the engine itself polls `hyprctl monitors`/`clients` about once per second (when `HYPRLAND_INSTANCE_SIGNATURE` is set and `hyprctl` is on PATH) and applies per-monitor fullscreen pauses through the same mechanism; it clears automatic pauses and resumes outputs if `hyprctl` or Hyprland goes away. The GUI does not send fullscreen pause lines; the `pause` command remains for manual control.
- `--info` prints version, protocols, outputs, EGL/GLES renderer, audio state, spec status and live counters from the stats socket (`frames`, `starved`, `recovered`, `slow_swaps`, `max_swap_ms`, `paused`, `starved_outputs`).

## Cell shader model

A basic spec supplies `vec4 cell(vec2 uv)` and presentation fields. The cell pass renders a grid of one-pixel-per-cell results; `uv` is the normalized canvas position of each cell centre (0..1, top-left origin after the shader flip). The result is:

- `rgb`: ink colour for that cell.
- `a`: brightness, mapped to a glyph index from the charset ramp or lookup table.

Uniforms available to legacy shaders: `u_time`, `u_aspect`, `u_grid`, `u_size`, `u_pointer`, `u_clicks`, plus any values from the spec's `uniforms` object or its `// defaults:` header line.

## Glyph pass

The glyph pass expands the cell grid to output resolution. For each cell it selects the glyph tile from the Pango/Cairo atlas (or the shape/dither path), applies the cell colour, blend and background, and draws the result to the layer surface. The `--export-base` path renders the plain layer composite at full resolution instead of ASCII cells, for painting depth templates.

## Stack pass pipeline

The stack pipeline works on cell-grid buffers with a colour side and a luma side:

1. **Layer source** (`stack/layer_source.glsl`): sample each layer image and depth map into the cell grid, applying rectangle placement, transform, rotation, parallax, bass inflation, fixed cursor warp/ripples, colour adjustments, duotone and opacity.
2. **Layer modules**: transform and contribution modules in the layer's chain are evaluated in order over the layer's screen-space bounds.
3. **Layer composite** (`stack/layer_composite.glsl`): blend the processed layer onto the canvas from bottom to top using the layer blend mode and opacity.
4. **Master modules**: the master chain runs over the whole canvas in the same way.
5. **Final convert** (`stack/final_convert.glsl`): map the final luma to glyph indices, apply dither/palette, and write cell values for the glyph pass.

Shared GLSL helpers live in `stack/module_common.glsl` and `stack/module_wrapper.glsl`. Up to four image layers are composited; each layer and the master node keep their own module chains.

## Spec format

The engine reads the desktop spec at `~/.config/asciiscape/my_image.json` and shader resources from `--lib` (`/usr/share/asciiscape/wallpapers/specs` or the checkout's `wallpapers/specs`).

A stack spec contains:

| Field | Meaning |
|---|---|
| `stack.version` | Stack schema version (1) |
| `stack.parallax_enabled` | Global parallax switch |
| `stack.audio_device` | Optional capture device override instead of `@DEFAULT_MONITOR@` |
| `charset`, `font`, `cell`, `aspect`, `maxCells`, `weight`, `fill`, `background`, `shape`, `dither`, `palette` | Presentation settings |
| `layout` | Monitor rectangles in physical millimetres (`name`, `x`, `y`, `w`, `h`) |
| `layers` | Image layers: `id`, `image`, `depth_image`, `rect`, `transform`, `rotation`, `opacity`, `inflate`, `blend`, colour adjustments, `modules` |
| `master` | Global node: `fixed` controls and `modules` |

Legacy single-shader specs keep `shader` (inline GLSL, a `.glsl` filename or `media`), `media`, `depth`, presentation fields and `uniforms`; they are parsed for command-line use, while the editor only writes stack specs (layer images are static images).

## Module manifest

`wallpapers/specs/stack/modules.json` is the single description of effect modules: `id`, `label`, `kind` (`transform` or `contribution`), `scopes` (`layer`, `master`), `usesDirection`, `cost`, shader path and parameter definitions (type, default, range, step, options, `audio` flag). The editor builds controls and the engine validates and runs chains from this manifest. Fixed master controls (cursor warp and click ripples) are also declared there.

## Preview and stats sockets

The running engine listens on the abstract Unix sockets `asciiscape-preview-<uid>` and `asciiscape-stats-<uid>`.

- Preview: a client connects and sends `frame min_x min_y max_x max_y max_dim\n` (bounds in millimetres). The engine renders one offscreen frame in its existing GL context and replies with an 8-byte little-endian `width,height` followed by `width*height*4` RGBA bytes, rows top-down. Only one client is served at a time; a new connection replaces the previous one.
- Stats: the client connects and receives the same counters printed by `--info` in the `stats:` line. The GUI's doctor uses `--info`, and the engine logs rate-limited starved/recovered/pause/slow-swap transitions to stderr.
- When the engine runs as a user service it has no GUI stdin pipe; pausing and preview/reload requests go through these sockets.

## Configuration and reload

- `engine.json` (frame rate, idle rate, quality, pointer strength, time speed, click effects) is watched and applied on change.
- The spec file and its shader directory are watched; uniform-only changes are applied in place, structural changes rebuild programs and buffers with the GL context current.
- The editor writes the spec atomically after edits and keeps `~/.config/asciiscape_gui.json` as the source of editor state. User presets are JSON snapshots of that config in `~/.config/asciiscape/presets/`.
