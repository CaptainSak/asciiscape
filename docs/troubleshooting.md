# Troubleshooting

This page covers diagnostics, fullscreen pause, memory limits, the user unit limits and logs.

## Diagnostics first

Run `asciiscape-doctor` (or `python3 doctor.py` from a checkout). It prints one bounded report with OK/WARN/FAIL sections:

- Version and paths: engine `--version`, expected version from `VERSION`, package version from `pacman`, engine and spec paths.
- Session and compositor: `XDG_CURRENT_DESKTOP`, `WAYLAND_DISPLAY`, engine `--info` protocols, outputs and EGL/GLES renderer.
- Monitor layout: stored config layout versus the engine's `--print-layout` geometry (a WARN means the engine and spec disagree on monitor positions).
- Audio: `parec` availability, PipeWire/PulseAudio unit states and capture processes.
- Python dependencies and GTK version (the GUI requires GTK 4.10 or newer).
- Clipboard tools: `wl-copy` and `wl-paste` (used by **Copy Diagnostics**).
- Depth model and cache: model presence/size and cached depth map count.
- Systemd user unit: existence, `is-active`, `is-enabled`, ordering and stale-binary check.
- Live spec and test render: validates the spec JSON and renders a headless test frame.
- Recent service journal errors: error-level lines from the current boot.

`asciiscape-doctor --json` emits the same report as JSON. The editor's **Engine → Copy Diagnostics** button runs the report and copies it with `wl-copy` (falling back to the GTK clipboard if `wl-copy` is unavailable or fails).

## Nothing appears or the engine exits

- The compositor must advertise `zwlr_layer_shell_v1`. GNOME/Mutter does not, so layer-shell wallpaper cannot run there. Hyprland, Sway, labwc, Wayfire and niri are verified; River needs a compatible separate window manager and is untested. Check `asciiscape-engine --info` for `protocols:` and `outputs:`.
- Check that the engine binary and the spec exist at the paths in the user unit (`systemctl --user cat asciiscape.service`). Running `asciiscape-engine --info` with the unit's `--spec`/`--lib` arguments prints the failing connection or spec error.
- If the service starts before the graphical session, the unit is ordered after `graphical-session.target`; restart it after logging in or let the GUI start it.

## Fullscreen and swap interval

- On Hyprland, the engine polls `hyprctl monitors`/`clients` about once per second itself (when `HYPRLAND_INSTANCE_SIGNATURE` is set and `hyprctl` is on PATH) and pauses the outputs hosting a fullscreen client through the normal pause path. Only those outputs pause; the other monitors keep rendering at their configured rates, and paused outputs resume on exit. This runs in the engine whether it was started from the editor or by the user service; the editor does not send fullscreen pause lines. The stdin/preview `pause` command remains available for manual control.
- On other compositors, or when `hyprctl` is unavailable, fullscreen pause is inactive and nothing is paused.
- The engine presents frames with swap interval 0. With interval 1, a swap can wait for presentation feedback that a compositor withholds for a layer surface covered by a fullscreen window; that wait blocks the single-threaded loop and stalls the other monitor. Interval 0 removes the wait, so an occluded output cannot stall the loop.
- Outputs whose frame callbacks are withheld are detected as starved: they switch to low-rate probe frames (2 fps) while keeping one generation-tracked callback outstanding, and resume normal pacing on the next current callback or an immediate redraw. The free monitor stays at its configured active/idle rate.
- Journal lines report rate-limited `paused`/`resumed`, `starved`, `recovered from starved` and `slow swap` transitions. Counters (`frames`, `starved`, `recovered`, `max_swap_ms`, `slow_swaps`, `paused`, `starved_outputs`) are available from `asciiscape-engine --info` or the stats socket.

## Memory and the user unit

- The generated user unit caps the engine at 300 MB and restarts it daily: `MemoryHigh=300M` and `MemoryMax=300M` (matching values so the cgroup enforces a hard ceiling without a reclaim phase), `RuntimeMaxSec=86400`, `Restart=always`, `RestartSec=0` and a start-limit burst so a crash loop does not spin.
- A restart of the service means the 300 MB cap was reached or the daily restart fired. `systemctl --user status asciiscape.service` shows the restart count; `memory.events` shows whether the cgroup hit `high` or `max`.
- Measure memory with `systemctl --user show -p MainPID --value asciiscape.service` and `ps -o rss,cmd -p <pid>`. The daily restart resets the process footprint.
- At higher frame rates and more outputs the engine uses more memory, so the cap is reached sooner and the service restarts more often.

## Audio problems

- The visualizer needs `parec` from `pipewire-pulse`; check `command -v parec` and `systemctl --user status pipewire pipewire-pulse wireplumber`.
- Right after login the audio server may not be ready. The engine retries capture every 2 seconds and logs the reason once per transition; it logs `capture recovered` when the stream joins.
- Silence while music plays usually means the capture is on the wrong device. The default is the monitor of the default output sink (`@DEFAULT_MONITOR@`); set `stack.audio_device` in the GUI config or `audio_device` in the spec to a specific `*.monitor` source. Microphones are never chosen by default.
- Capture only runs when an audio-sensitivity parameter is above zero or a layer uses Inflate. With capture off, audio values are zero and the visualizer is a pass-through.

## Depth maps

- The first generation downloads the quantized Depth Anything V2 Small ONNX model (about 27 MB) to `~/.cache/asciiscape/depth-anything-v2-small.onnx`; later runs work offline.
- The runtime comes from the optional `python-onnxruntime-cpu` package (`sudo pacman -S python-onnxruntime-cpu`; the `-cuda`, `-rocm` and `-opt-*` variants also provide the module). Without it, the model or network access, layers render without parallax.
- Manual **Select Depth** and **Export Template** still work, and painted depth templates can be assigned by hand. For custom depth maps without the ONNX package, the browser-based OWL3D Depth Map Generator (https://owl3d.com/tools/depth-map-generator) runs the same Depth Anything V2 Small model (Apache-2.0) locally in the browser; download the result and assign it with **Select Depth**.
- Depth maps are cached by image content hash in `~/.cache/asciiscape/`. Clearing that cache forces regeneration; user-selected depth files outside the cache are never overwritten.

## Upgrades and stale processes

- A running service keeps the old engine binary after a package upgrade. The GUI detects the stale binary on launch and restarts the user service; manually run `systemctl --user restart asciiscape.service` to apply an upgrade immediately. The doctor reports stale instances.
- If the wallpaper stops animating after an upgrade, check `journalctl --user -u asciiscape.service -b -n 100 --no-pager` for protocol or shader errors and restart the unit.

## Logs

- Service logs: `journalctl --user -u asciiscape.service -b -n 100 --no-pager`. Error-level lines are summarised by the doctor.
- Engine stderr includes one-time startup lines and rate-limited transition lines (`starved`, `recovered`, `pause`, `slow swap`) with suppressed counts.
- When started from the editor with **Start**, the engine's stderr is written to a temporary log file (`asciiscape-engine-*.log` in the temp directory) and the editor shows status in the footer.

## Issue reports

Attach the full `asciiscape-doctor` output (or `asciiscape-doctor --json`), the journal tail above, the compositor and GPU/EGL renderer lines from `asciiscape-engine --info`, the install source (package or git checkout), and steps to reproduce. The bug report template in `.github/ISSUE_TEMPLATE/bug_report.md` lists these fields.
