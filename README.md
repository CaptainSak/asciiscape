<p align="center"><img src="asciiscape.svg" alt="Asciiscape logo" width="220"></p>

# Asciiscape

A Wayland-native ASCII wallpaper engine. It renders images as live ASCII art behind your windows; effect modules animate the result and per-layer depth maps drive pointer parallax while the cursor is over visible wallpaper (a window under the cursor takes the pointer, so parallax holds its last position).

## Gallery
![ASCII wallpaper in motion](assets/demo.gif)

*ASCII wallpaper in motion*

![Asciiscape running on the Hyprland desktop](assets/desktop.png)

*Desktop wallpaper across two monitors*

![Asciiscape editor with layers and effect stack](assets/editor.png)

*Editor with layers, effect stack and live preview*

![Audio visualizer effect animation](assets/demo2.gif)

*Audio-reactive visualizer*

## Features
- Canvas layout in physical millimetres, so layers keep their real position across monitors and DPI settings.
- Per-layer depth parallax and bass-driven depth inflation; automatic AI depth maps with Depth Anything V2 Small (the 27 MB model downloads once, then works offline).
- Live preview rendered by the running engine daemon; `wlr-layer-shell` background surfaces, one per output, on EGL + OpenGL ES 2.
- Audio-reactive visualizer with spectrum bars, chromatic aberration, palette grade and waves.

## Requirements
Wayland compositor with `wlr-layer-shell` (verified on Hyprland, Sway, labwc, Wayfire and niri; River needs a compatible separate window manager and is untested; not GNOME/Mutter). On Hyprland, a monitor hosting a fullscreen window pauses automatically while the others keep rendering; the engine handles this. Engine: EGL + OpenGL ES 2, wayland-client, pango/cairo. GUI: GTK 4.10 or newer, Python 3 with PyGObject, Pycairo, numpy and Pillow. Optional: `python-onnxruntime-cpu` (CPU build; the `-cuda`, `-rocm` and `-opt-*` variants also provide the module) for AI depth maps, `pipewire-pulse` for audio capture, `wl-clipboard` for Copy Diagnostics.

## Install

### Arch package
Download `asciiscape-0.8.2-1-x86_64.pkg.tar.zst` from the [latest release](https://github.com/CaptainSak/asciiscape/releases/latest), then install it:

```sh
sudo pacman -U ./asciiscape-0.8.2-1-x86_64.pkg.tar.zst
```

### From source
Build dependencies: `gcc`, `pkgconf`, `wayland-scanner`, `wayland-protocols`, and the development headers for `wayland`, `wayland-egl`, `egl`, `glesv2` and `pangocairo`.

```sh
git clone https://github.com/CaptainSak/asciiscape.git
cd asciiscape
make -C native
python3 gui.py
```

Or build and install the Arch package from the checkout with `makepkg -si`. There is no AUR package yet. Other distros: [building](docs/building.md) (source build).

## Use
1. Launch **Asciiscape** from the application menu or run `asciiscape`.
2. Add an image to a layer and position it on the canvas; set the cell size (smaller cells mean more detail and more GPU cost).
3. Adjust parallax and inflate; a depth map is generated in the background, or use **Generate Depth** / **Select Depth**.
4. Add effect modules and press **Start** to run the engine while the editor is open; **Start service** installs the user service so the wallpaper keeps running after you close the editor.

Without the ONNX package, use **Export Template** and paint a depth map, or generate one in the browser with the OWL3D Depth Map Generator (https://owl3d.com/tools/depth-map-generator), which runs the same Depth Anything V2 Small model (Apache-2.0) locally in the browser; assign the result with **Select Depth**.

### Image appearance

The engine has a lot of features, and that's in part because it's kinda hard to make images work as they are. For starters, the brightness of the original image gets dimmed as a byproduct of the ASCII structure: each character not only gives its colour, but also a whole lot of black around the character. If you want to experiment with fuller cells, I recommend checking the glyph shape settings in the Engine tab, but overall I'd recommend experimenting with the effects. Don't expect the image you upload to work out of the box — you need to tinker for a bit to get a good result, as each image is its own world.

## Audio
The Audio Visualizer captures audio from the monitor of the default output sink (`@DEFAULT_MONITOR@`) through `parec` from `pipewire-pulse`. It never captures the microphone unless the stack's `audio_device` names a microphone source. Capture runs only while an audio-sensitive parameter or depth inflation is active. See [docs/audio.md](docs/audio.md) for parameters and behavior.

## Engine CLI
```sh
# live wallpaper on every output
asciiscape-engine --spec ~/.config/asciiscape/my_image.json --lib /usr/share/asciiscape/wallpapers/specs
# built-in presets (fluid, flow, matrix, yin-yang), or a still frame
asciiscape-engine matrix
asciiscape-engine --spec ~/.config/asciiscape/my_image.json --lib /usr/share/asciiscape/wallpapers/specs --snapshot out.png --size 3840x2160 --seconds 4
```
Flags: `--spec FILE`, `--lib DIR`, `--snapshot OUT.png|-`, `--size WxH`, `--seconds S`, `--pointer X,Y`, `--record FPS`, `--warmup S`, `--print-layout`, `--version`, `--info`.

## Troubleshooting
- Run `asciiscape-doctor` first; it reports version and paths, compositor protocols, monitors, audio, Python/GTK, depth model, systemd unit and recent journal errors (`--json` for machine-readable output). Attach its output, the journal tail, compositor/GPU and steps to reproduce in issue reports (`.github/ISSUE_TEMPLATE/bug_report.md`; GPU, driver or compositor problems: `gpu_report.md`).
- Nothing appears: the compositor must provide `zwlr_layer_shell_v1` (check `asciiscape-engine --info`); GNOME/Mutter cannot host layer-shell wallpaper.
- Audio silent after login: the engine retries `parec` every 2 seconds until the audio server is available; check `systemctl --user status pipewire pipewire-pulse wireplumber`.
- No depth maps: generation downloads the 27 MB Depth Anything V2 Small ONNX model to `~/.cache/asciiscape/` and needs `python-onnxruntime-cpu` (`sudo pacman -S python-onnxruntime-cpu`); without it, the model or the network, layers render without parallax and manual depth selection still works. Alternatives: **Export Template** + **Select Depth**, or the browser-based OWL3D Depth Map Generator (https://owl3d.com/tools/depth-map-generator), which runs the same Depth Anything V2 Small model (Apache-2.0) locally in the browser.
- Memory: the app is capped at 300 MB.
- Fullscreen: on Hyprland the engine detects fullscreen clients itself and pauses only the monitor(s) hosting them, resuming on exit while other monitors keep rendering; see [docs/troubleshooting.md](docs/troubleshooting.md).
- After a package upgrade: restart the service (`systemctl --user restart asciiscape.service`) or let the GUI detect the stale engine.

## How it works
| Piece | Purpose |
|---|---|
| `native/` | C engine: EGL/GLES2, layer-shell surfaces, cell shader, glyph atlas, effect stack, audio analysis |
| `gui.py`, `wallpapers/specs/stack/` | GTK 4 editor and the effect module manifest with GLSL shaders |
| `preview.py`, `canvas_logic.py`, `workspace_model.py` | Preview client, canvas geometry and GTK-free config/spec model |
| `depth_ai.py`, `auto_depth.py`, `doctor.py` | AI depth inference, background controller and diagnostics |

Detailed reference: [architecture](docs/architecture.md), [effects](docs/effects.md), [audio](docs/audio.md), [troubleshooting](docs/troubleshooting.md).

## Configuration
| Path | Contents |
|---|---|
| `~/.config/asciiscape_gui.json` | editor state: layers, effect stack, presentation and engine settings |
| `~/.config/asciiscape/my_image.json` | stack spec read by the engine |
| `~/.config/asciiscape/engine.json` | frame rate, idle rate, quality, pointer strength, speed, click effects |
| `~/.config/asciiscape/presets/`, `~/.cache/asciiscape/` | saved user presets; depth model and cached depth maps |

## Credits
The ASCII cell renderer and shader design are based on [asciiscape](https://github.com/cYoren/asciiscape) by cYoren (MIT, `licenses/cYoren-MIT.txt`). The fluid preset is ported from [asciify](https://asciify.org) (MIT, `licenses/asciify-engine-MIT.txt`). Image loading uses stb_image (`licenses/stb_image-MIT.txt`). AI depth maps use Depth Anything V2 Small (Apache-2.0, `licenses/depth-anything-v2-NOTICE.txt`).

## License
GPL-3.0-or-later. See `LICENSE` and the third-party notices in `licenses/`.
