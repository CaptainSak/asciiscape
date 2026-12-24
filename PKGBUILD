# Maintainer: Captain_Sak <sakioth@hotmail.com>
pkgname=asciiscape
pkgver=0.8.0
pkgrel=1
pkgdesc="Wayland-native ASCII wallpaper engine with a GTK4 editor and per-layer AI depth parallax"
arch=('x86_64')
url="https://github.com/captainsak/asciiscape"
license=('GPL-3.0-or-later')
depends=(
  'wayland'
  'libglvnd'
  'pango'
  'cairo'
  'glib2'
  'python'
  'python-gobject'
  'python-cairo'
  'gtk4'
  'librsvg'
  'hicolor-icon-theme'
  'desktop-file-utils'
  'python-numpy'
  'python-pillow'
)
makedepends=(
  'gcc'
  'pkgconf'
  'wayland-protocols'
)
optdepends=(
  'mesa: EGL and GLES2 drivers for Intel, AMD and software rendering'
  'python-onnxruntime-cpu: AI depth-map generation (Depth Anything V2)'
  'pipewire-pulse: audio reactivity capture via parec (monitor of the default sink)'
  'wl-clipboard: Copy Diagnostics to the clipboard on Wayland (wl-copy)'
)
# Local-checkout build: compiles straight from the source tree, no remote source.
source=()
sha256sums=()

build() {
  cd "$startdir"
  make -C native CFLAGS="$CFLAGS -Wall" LDFLAGS="$LDFLAGS"
}

package() {
  cd "$startdir"

  install -Dm755 native/asciiscape-engine "$pkgdir/usr/bin/asciiscape-engine"

  install -d "$pkgdir/usr/share/asciiscape"
  install -m644 gui.py preview.py canvas_logic.py layer_ids.py workspace_model.py depth_ai.py auto_depth.py style.css doctor.py VERSION \
    "$pkgdir/usr/share/asciiscape/"
  cp -r wallpapers "$pkgdir/usr/share/asciiscape/"
  # The GUI writes its working spec to ~/.config; never ship a stale one.
  rm -f "$pkgdir/usr/share/asciiscape/wallpapers/specs/my_image.json"

  install -Dm644 asciiscape.svg \
    "$pkgdir/usr/share/icons/hicolor/scalable/apps/asciiscape.svg"
  install -Dm644 com.asciiscape.frontend.desktop \
    "$pkgdir/usr/share/applications/com.asciiscape.frontend.desktop"

  install -Dm644 LICENSE "$pkgdir/usr/share/licenses/$pkgname/LICENSE"
  install -d "$pkgdir/usr/share/licenses/$pkgname/licenses"
  cp -r licenses/. "$pkgdir/usr/share/licenses/$pkgname/licenses/"

  printf '%s\n' '#!/bin/sh' 'exec python3 /usr/share/asciiscape/gui.py "$@"' \
    > "$srcdir/asciiscape"
  install -Dm755 "$srcdir/asciiscape" "$pkgdir/usr/bin/asciiscape"
  printf '%s\n' '#!/bin/sh' 'exec python3 /usr/share/asciiscape/doctor.py "$@"' \
    > "$srcdir/asciiscape-doctor"
  install -Dm755 "$srcdir/asciiscape-doctor" "$pkgdir/usr/bin/asciiscape-doctor"
}
