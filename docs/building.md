# Building from source

The engine needs a C compiler, `make`, `pkg-config` (or `pkgconf`), `wayland-scanner` with the `wayland-protocols` XMLs, and development headers for `wayland-client`, `wayland-egl`, EGL, OpenGL ES 2, Pango and Cairo (GLib comes transitively). The engine build itself needs no Python.

Arch/CachyOS is the only distribution with an upstream package: `PKGBUILD` in the checkout is the canonical build definition. Fedora and Debian build from the same source with their own package names.

## Build packages

| Dependency | Arch/CachyOS | Fedora 45 | Debian 13 |
|---|---|---|---|
| Toolchain | `gcc`, `make`, `pkgconf` | `gcc`, `make`, `pkgconf-pkg-config` | `gcc`, `make`, `pkg-config` |
| Wayland client and scanner | `wayland` | `wayland-devel` | `libwayland-dev`, `libwayland-bin` |
| Wayland protocol XMLs | `wayland-protocols` | `wayland-protocols-devel` | `wayland-protocols` |
| EGL and GLES2 headers | `libglvnd` | `mesa-libEGL-devel` | `libegl-dev`, `libgles-dev` |
| Pango, Cairo and GLib headers | `pango`, `cairo`, `glib2` | `pango-devel`, `cairo-devel`, `glib2-devel` | `libpango1.0-dev`, `libcairo2-dev`, `libglib2.0-dev` |

On Fedora, `wayland-devel` provides `wayland-scanner`; there is no separate scanner package. On Debian, `libwayland-bin` provides it.

## Runtime packages

| Dependency | Arch/CachyOS | Fedora 45 | Debian 13 |
|---|---|---|---|
| Python and GTK 4 editor | `python`, `python-gobject`, `python-cairo`, `python-numpy`, `python-pillow`, `gtk4`, `librsvg` | `python3`, `python3-gobject`, `python3-cairo`, `python3-numpy`, `python3-pillow`, `gtk4` | `python3`, `python3-gi`, `python3-gi-cairo`, `python3-cairo`, `python3-numpy`, `python3-pil`, `libgtk-4-1`, `gir1.2-gtk-4.0` |
| EGL and GLES2 drivers | `mesa` (or the NVIDIA driver) | `mesa-libEGL`, `mesa-dri-drivers`, `libglvnd` | `libegl1`, `libgles2`, `libegl-mesa0`, `libgl1-mesa-dri` |

Optional extras: `python-onnxruntime-cpu` on Arch/CachyOS for AI depth maps (AI depth is optional everywhere; without it, painted templates and OWL3D depth maps work, see the README); `pipewire-pulse` for audio capture through `parec`; `wl-clipboard` for Copy Diagnostics.

## Build and run

```sh
git clone https://github.com/CaptainSak/asciiscape.git
cd asciiscape
make -C native
python3 gui.py
```

On Arch/CachyOS, `makepkg -si` in the checkout builds and installs the package instead. There are no Fedora or Debian packages; run the engine and editor from the checkout or install the files yourself. `make -C native` needs no Python; the GUI needs a Wayland session with a `wlr-layer-shell` compositor and an EGL + OpenGL ES 2 driver.

The GUI's **Start service** switch installs a systemd user service. On systems without systemd, run `asciiscape-engine --spec SPEC --lib DIR` directly or from your own service manager; see the README for the engine CLI and [architecture](architecture.md) for the spec paths.
