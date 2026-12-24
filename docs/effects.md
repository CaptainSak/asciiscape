# Effects

Effect modules are configurable GLSL passes declared in one manifest and chained per layer or over the whole canvas.

## Module model

- Modules are defined in `wallpapers/specs/stack/modules.json` with an `id`, `label`, `category`, `description`, `kind`, `scopes`, `usesDirection`, `cost`, shader file and parameter list.
- `kind = "transform"` modules rewrite the node's colour and luma buffers in place: `grade`, `plasma`, `bloom`, `visualizer`, `glitch`, `crt`, `vhs`.
- `kind = "contribution"` modules blend a generated result over the node: `rain` (blend mode, opacity/amount, optional `rain_only`).
- `scopes` lists where a module is allowed: `layer`, `master`, or both. Every shipped module supports both.
- A chain runs in editor order, top to bottom. Each instance has `enabled`, `amount`, `data` (`previous` or `source` input), optional `blend` for contributions, and `direction` when `usesDirection` is true.
- Parameter types are `float` (min, max, step, default), `bool`, `colour` (`#rrggbb`), `enum` (labelled integer options) and `int`. Values are returned to the manifest range; float controls snap to the declared step and to exact 0 when the range includes 0.
- Sliders with a manifest default show a reset button when changed. **Reset to Defaults** on a module restores the manifest defaults for that instance.

## Shipped modules

| Module | Kind | Main parameters | Behavior |
|---|---|---|---|
| Grade | transform | `brightness` 0.1-3, `vibrancy` 0.5-2.5, optional tint (`tint_strength` 0-1, shadow/highlight colours) | Brightness and saturation adjustment with an optional two-colour gradient tint. |
| ASCII Rain | contribution | `amount` 0-8, `speed` 0.01-0.2, `len`, `speed_var`, `glow`, `width`, `gap`, `color`, `blend`, `rain_only`, optional highlights | Slanted ASCII rain streaks with glow and optional luma-threshold highlights. |
| Plasma | transform | `speed` 0.1-3, `scale` 1-20, `blend` 0-1 | Animated plasma colour field blended over the base. |
| Bloom | transform | `mode` (Normal, Horizontal, Vertical, Radial), `strength` 0-2, `threshold` 0-1, `noise_amount`, `noise_speed`, `reach` 0-0.1, `spokes` 4-16 | Noise-modulated highlight glow with directional star modes. |
| Audio Visualizer | transform | `gain` 0-2, `layout`, colour stops, `hue_shift`, `rgb_spread`, `clean_fade`, `dynamic_saturation`, `base_brightness`, `depth`, `streak`, `spectrum`, `trail`, `chroma`, `threshold` | Audio-driven chromatic aberration, spectrum bars, palette grade, dynamic brightness and waves. See [audio.md](audio.md). |
| Glitch | transform | `frequency` 1-20, `intensity` 0-0.2 | Row-band RGB displacement and luma pulses. |
| CRT Scanlines | transform | `density` 50-500 | Periodic scanline darkening along the effect direction. |
| VHS | transform | `tracking_speed` 0-0.5, `noise_amt` 0-0.5 | Moving tracking band and film grain. |

The master node also exposes fixed controls independent of the module chain: cursor warp (`cursor_enabled`, `warp_strength`, `warp_radius`, `warp_plateau`, `warp_shape`) and click ripples (`ripple_enabled`, `ripple_speed`, `ripple_freq`, `ripple_width`). They deform sampling around the pointer and recent clicks before effects read the image.

## Direction frame

Directional effects share one rotated physical-millimetre frame centred on the canvas. For a canvas of width `W` and height `H` in millimetres and a direction angle `theta`:

- A canvas point is rotated about the canvas centre by `theta`.
- The rotated bounding half-extents are `hx = (|cos theta| W + |sin theta| H) / 2` and `hy = (|sin theta| W + |cos theta| H) / 2`.
- Rotated offsets are normalized by `hx`/`hy` into 0..1 so every point stays in range at any angle and aspect ratio, with symmetric coverage across 180 degrees.

Rain columns and drop movement, VHS tracking, bloom streaks and spokes, visualizer chromatic aberration/waves/spectrum, plasma, CRT scanlines and glitch rows all consume this frame. Grade does not use direction, so the Direction control is hidden for it. A direction of 0 is the unrotated default.

## Shader conventions

- Modules receive the shared helper library (`stack/module_common.glsl`) with cell-grid sampling, luma helpers, the direction helpers, audio uniforms and the node extent.
- Node extents are passed in millimetres: a layer node uses the axis-aligned bounds of its rotated rectangle; the master node uses the global canvas bounds.
- Modules are compiled with a wrapper that mixes the module result over the previous buffers by `amount` and packs colour and luma into two passes. Transform modules implement `ap_transform()` (or `ap_transform_raw()` when they own amount); contribution modules implement `ap_contribution()` returning RGB plus coverage, blended with the instance's blend mode, amount and `rain_only` where applicable.
- The manifest's `cost` value is a descriptive class (`low`, `medium`, `high`).

## Presets and defaults

- The manifest holds the defaults for every module parameter and every fixed master control. The editor initializes new instances from those defaults and clamps loaded values to the manifest ranges.
- `~/.config/asciiscape_gui.json` stores the full editor state: layers with their chains, master fixed values and modules, stack settings, presentation/engine settings and UI flags. `~/.config/asciiscape/my_image.json` is the compiled stack spec the engine watches; it is derived from the same state and is not edited by hand during normal use.
- **Save** writes the current editor state to a JSON preset in `~/.config/asciiscape/presets/`. **Load** reads a preset file from anywhere and replaces the workspace. The preset dropdown lists presets from that directory.
- Config files from older formats are not migrated: an unrecognized or legacy config is replaced with fresh defaults (empty workspace, manifest module defaults) and the old file's keys are reported in the migration report. Configs carrying the current `config_version` are sanitized and preserved; unknown keys are dropped and reported.
- `monitor_layout` stores per-monitor `x`/`y` offsets in millimetres when the layout is customized; otherwise the engine's `--print-layout` geometry is used.
- Built-in presets (`fluid`, `flow`, `matrix`, `yin-yang`) are compiled into the engine and selected by name on the command line; they are independent of the editor workspace and stack modules.

## Chain example

A module instance in the compiled spec looks like this:

```json
{"type": "rain", "enabled": true, "amount": 0.8, "blend": "screen",
 "data": "source", "direction": 30.0,
 "params": {"speed": 0.04, "len": 0.2, "color": "#99c1f1"}}
```

- `type` matches a manifest module id.
- `enabled` skips the instance without removing its parameters.
- `data` selects whether the module reads the previous chain result (`previous`) or the node source (`source`).
- `blend` is used by contribution modules and accepts `normal`, `add`, `multiply`, `screen`, `overlay` or `difference`.
- `direction` is present only for modules with `usesDirection`; it is in degrees, 0-360.
- `params` holds validated values for every manifest parameter; `amount` scales the module result.

## Audio-sensitive parameters

Manifest parameters marked `audio: true` count as audio-sensitive. The engine starts capture only when an enabled module has one of those parameters above zero (or a layer uses Inflate), and stops capture when nothing needs it. The audio values themselves are shared by every module and described in [audio.md](audio.md).
