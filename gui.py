#!/usr/bin/env python3
import os
# Default the editor to the GL renderer: on this NVIDIA/Vulkan setup the default
# Vulkan GSK renderer makes GdkTexture uploads ~6x more expensive in CPU than GL.
# Respect an explicit GSK_RENDERER from the environment.
if "GSK_RENDERER" not in os.environ:
    os.environ["GSK_RENDERER"] = "gl"
import gi
gi.require_version('Gtk', '4.0')
gi.require_version('GdkPixbuf', '2.0')
gi.require_version('Graphene', '1.0')
gi.require_version('Gsk', '4.0')
from gi.repository import Gtk, GLib, Pango, Gdk, GdkPixbuf, Gio, Graphene, Gsk, GObject
import cairo
import subprocess
import sys
import json
import tempfile
import copy
import math
import threading
import queue
import shutil

from canvas_logic import CanvasLogic, DragMode
from layer_ids import ensure_layer_ids, sanitize_layers, move_layer, is_valid_layer_id, new_layer_id
from preview import PreviewManager
from workspace_model import (
    load_manifest, migrate_config, emit_stack_spec, new_module_instance,
    CONFIG_VERSION, LAYER_DEFAULTS, PRESENTATION_DEFAULTS, ENGINE_DEFAULTS,
    snap_slider_value, slider_at_default,
    parse_print_layout, detect_audio_service_units, should_poll_fullscreen,
    fullscreen_monitor_names, copy_to_clipboard,
    gtk_version_supported,
    BLEND_LABELS, parse_proc_start_epoch, service_binary_is_stale,
    set_layer_image,
)
from auto_depth import AutoDepthController, backfill_targets, needs_depth, onnx_missing_message

SCRIPT_DIR   = os.path.dirname(os.path.abspath(__file__))
INSTALL_DIR  = "/usr/share/asciiscape"
CONFIG_FILE  = os.path.expanduser("~/.config/asciiscape_gui.json")
ENGINE_CFG   = os.path.expanduser("~/.config/asciiscape/engine.json")

# Running from the git checkout wins; otherwise use the installed copy.
def _resource(local, installed):
    return local if os.path.exists(local) else installed

ENGINE_PATH  = _resource(os.path.join(SCRIPT_DIR, "native", "asciiscape-engine"),
                         "/usr/bin/asciiscape-engine")
SPEC_PATH    = os.path.expanduser("~/.config/asciiscape/my_image.json")
SHADER_NAME  = "effects.glsl"
LIB_PATH     = _resource(os.path.join(SCRIPT_DIR, "wallpapers", "specs"),
                         os.path.join(INSTALL_DIR, "wallpapers", "specs"))
PRESET_DIR   = _resource(os.path.join(SCRIPT_DIR, "wallpapers", "presets"),
                         os.path.join(INSTALL_DIR, "wallpapers", "presets"))
USER_PRESET_DIR = os.path.expanduser("~/.config/asciiscape/presets")
DOCTOR_PATH  = _resource(os.path.join(SCRIPT_DIR, "doctor.py"),
                         os.path.join(INSTALL_DIR, "doctor.py"))
CSS_PATH     = _resource(os.path.join(SCRIPT_DIR, "style.css"),
                         os.path.join(INSTALL_DIR, "style.css"))


SYSTEMD_DIR  = os.path.expanduser("~/.config/systemd/user")
SERVICE_FILE = os.path.join(SYSTEMD_DIR, "asciiscape.service")

def load_stylesheet():
    display = Gdk.Display.get_default()
    if display is None:
        return
    if not os.path.exists(CSS_PATH):
        print(f"style.css not found at {CSS_PATH}", file=sys.stderr)
        return
    provider = Gtk.CssProvider()
    try:
        provider.load_from_path(CSS_PATH)
    except GLib.Error as e:
        print(f"style.css rejected: {e.message}", file=sys.stderr)
        return
    Gtk.StyleContext.add_provider_for_display(
        display, provider, Gtk.STYLE_PROVIDER_PRIORITY_APPLICATION)

MAX_LAYERS = 4


def _gdk_set_clipboard(text):
    """Fallback clipboard path via Gdk.Clipboard. Returns (ok, detail)."""
    disp = Gdk.Display.get_default()
    clip = disp.get_clipboard() if disp else None
    if clip is None:
        return False, "no display clipboard"
    clip.set(Gdk.ContentProvider.new_for_bytes(
        "text/plain;charset=utf-8", GLib.Bytes.new(text.encode("utf-8"))))
    return True, "Gdk.Clipboard"

DEFAULT_LAYER = {
    "id": "", "image": "", "depth_image": "", "x": 0, "y": 0, "w": 300, "h": 200,
    "zoom": 1.0, "pan_x": 0.0, "pan_y": 0.0, "parallax_str": 0.01,
    "rotation": 0.0, "blend": 0, "inflate": 0.0,
    "brightness": 1.0, "contrast": 1.0, "saturation": 1.0, "gamma": 1.0,
    "hue_shift": 0.0, "invert": False,
    "duotone_enabled": False, "duotone_intensity": 1.0,
    "duotone_shadow_hex": "#000000", "duotone_high_hex": "#ffffff",
    "opacity": 1.0, "modules": []
}

DEFAULTS = {
    "layers": [DEFAULT_LAYER.copy() for _ in range(MAX_LAYERS)],
    "charset": " .:-=+*#%@", "font": "JetBrains Mono, monospace",
    "cell": 8.0, "aspect": 0.55, "max_cells": 40000.0, "weight": 400.0,
    "fill": 0.15, "background": "#000000", "shape": 0, "dither": 0, "palette": "",
    "cursor_enabled": True, "warp_strength": 1.5, "warp_radius": 0.15, "warp_plateau": 0.6, "warp_shape": 1.0,
    "ripple_enabled": True, "ripple_speed": 1.0, "ripple_freq": 40.0, "ripple_width": 0.2, "parallax_enabled": True,
    "vibrancy": 1.2, "brightness": 1.0, "bloom_type": 1, "bloom_str": 0.8, "bloom_thresh": 0.6,
    "bloom_noise_amp": 0.01, "bloom_noise_speed": 2.0, "bloom_img_warp_amp": 0.0,
    "plasma_enabled": False, "plasma_speed": 0.6, "plasma_scale": 6.0, "plasma_blend": 1.0,
    "direction_deg": 0.0, "rain_enabled": True, "rain_amount": 0.3, "rain_blend": 0.5, "rain_speed": 0.03, "rain_hex": "#00ff44",
    "rain_len": 0.2, "rain_speed_var": 1.0, "rain_glow": 0.5, "rain_width": 0.8, "rain_gap": 1.0,
    "rain_highlight_enabled": True, "rain_highlight_thresh": 0.7, "rain_highlight_boost": 1.5,
    "rain_only": False,
    "crt_enabled": False, "crt_density": 200.0, "glitch_enabled": False, "glitch_freq": 5.0, "glitch_intensity": 0.05,
    "vhs_enabled": False, "noise_amt": 0.1, "tracking_speed": 0.1, "tint_enabled": False, "tint_strength": 1.0,
    "tint_shadow_hex": "#000000", "tint_high_hex": "#ffffff",
    "fps": 24.0, "idle_fps": 12.0, "quality": 1.0, "pointer": 1.0, "speed": 1.0, "clicks": False,
    "autostart_enabled": False, "lock_layers": False, "lock_monitors": False,
    "auto_depth": True,
}

_STRUCTURAL_KEYS = {"charset", "font", "cell", "aspect", "max_cells", "weight", "fill", "background", "shape", "dither", "palette"}
_SPEC_EXCLUDE = _STRUCTURAL_KEYS | {"layers", "depth", "fps", "idle_fps", "quality", "pointer", "speed", "clicks"}
_HEX_MAP = {"rain_hex": "rain_color", "tint_shadow_hex": "tint_shadow", "tint_high_hex": "tint_high"}

SHAPE_NAMES = ["Atlas (Font Glyphs)", "Solid Square", "Circle", "Ring", "Hollow (Dim Base)", "Beveled", "Cross", "Diamond", "Vertical Bars", "Diagonal Slashes", "Shaded Blocks", "Pixels", "CMYK Halftone", "Hex (Cells)", "Triangle", "Grid", "Particles"]
DITHER_NAMES = ["None (Smooth)", "Bayer 2x2", "Bayer 4x4", "Bayer 8x8", "Bayer 8x8 + 2x2", "Clustered Dot", "Radial", "Horizontal Lines", "Vertical Lines", "Diagonal Lines", "White Noise", "Blue Noise"]

# Window and paned bounds. The minimum window still fits 1280x720 and 1366x768
# laptop screens. The right sidebar stays within [SIDEBAR_MIN_WIDTH,
# SIDEBAR_MAX_WIDTH], defaults to ~45% of the setup area, and leaves the rest
# to the canvas; vertical panes keep minimum heights so no pane closes fully.
MIN_WIN_WIDTH = 1024
MIN_WIN_HEIGHT = 640
SIDEBAR_MIN_WIDTH = 360
SIDEBAR_MAX_WIDTH = 560
SIDEBAR_FRACTION = 0.45
MIN_LEFT_WIDTH = 380
LAYER_PANE_MIN_HEIGHT = 96
FX_PANE_MIN_HEIGHT = 96
EDITOR_PANE_MIN_HEIGHT = 150
PANED_HANDLE = 6

def sidebar_width_for(total_width):
    """Preferred sidebar width for a given setup-pane width."""
    total = float(total_width or 0)
    return int(round(max(SIDEBAR_MIN_WIDTH, min(SIDEBAR_MAX_WIDTH, total * SIDEBAR_FRACTION))))

def clamp_sidebar_position(pos, total_width):
    """Clamp a horizontal Gtk.Paned position so the sidebar stays in bounds
    and the canvas keeps at least MIN_LEFT_WIDTH."""
    if total_width <= 1:
        return int(pos)
    max_side = min(SIDEBAR_MAX_WIDTH, max(SIDEBAR_MIN_WIDTH,
                                         total_width - MIN_LEFT_WIDTH - PANED_HANDLE))
    side = total_width - int(pos) - PANED_HANDLE
    side = max(SIDEBAR_MIN_WIDTH, min(max_side, side))
    return int(max(0, total_width - PANED_HANDLE - side))

def clamp_paned_position(pos, total, start_min, end_min):
    """Clamp a vertical Gtk.Paned position so both panes keep their minimum height."""
    if total <= 1:
        return int(pos)
    lo = max(0, min(int(start_min), total))
    hi = max(lo, total - int(end_min) - PANED_HANDLE)
    return int(max(lo, min(hi, int(pos))))


class CanvasWidget(Gtk.Widget):
    def __init__(self, app, on_layer_selected):
        super().__init__()
        self.app = app
        self.on_layer_selected = on_layer_selected
        self.logic = CanvasLogic(app.monitor_geometry)
        self.frame = None          # Gdk.Texture of the last preview frame (None = fallback)
        self._frame_texture = None
        self.hint = None           # fallback text when no live frame is available
        self.selected_layer = -1
        self.drag_mode = DragMode.NONE
        self.drag_layer_start = None
        self.drag_layer_idx = -1
        self.dragged_monitor = None
        self.drag_monitor_start = None
        # Overlay layer: a cached Gsk render node built only when geometry,
        # selection, drag state, hint or widget size/scale changes.
        self._overlay_node = None
        self._overlay_dirty = True
        self._overlay_size = (-1, -1)
        self._overlay_scale = 0.0
        self._overlay_tex_cache = {}

        self.set_hexpand(True)
        self.set_vexpand(True)
        try:
            self.set_overflow(Gtk.Overflow.HIDDEN)
        except Exception:
            pass

        click = Gtk.GestureClick()
        click.connect("pressed", self.on_click)
        self.add_controller(click)

        drag = Gtk.GestureDrag()
        drag.connect("drag-begin", self.on_drag_begin)
        drag.connect("drag-update", self.on_drag_update)
        drag.connect("drag-end", self.on_drag_end)
        self.add_controller(drag)

        mid_drag = Gtk.GestureDrag.new()
        mid_drag.set_button(2)
        mid_drag.connect("drag-begin", self.on_mid_drag_begin)
        mid_drag.connect("drag-update", self.on_drag_update)
        mid_drag.connect("drag-end", self.on_drag_end)
        self.add_controller(mid_drag)

        scroll = Gtk.EventControllerScroll.new(Gtk.EventControllerScrollFlags.VERTICAL)
        scroll.connect("scroll", self.on_scroll)
        self.add_controller(scroll)

    # ---- presentation ---------------------------------------------------------

    def queue_draw(self):
        # Python-side invalidations redraw the overlay too; frame-only updates
        # use super().queue_draw() directly so the cached overlay node is reused.
        self._overlay_dirty = True
        super().queue_draw()

    def set_frame(self, texture):
        self.frame = texture
        self._frame_texture = texture
        super().queue_draw()

    def clear_frame(self):
        if self.frame is not None or self._frame_texture is not None:
            self.frame = None
            self._frame_texture = None
            super().queue_draw()

    def set_hint(self, text):
        if text != self.hint:
            self.hint = text
            self.queue_draw()

    def _render_scale(self):
        try:
            native = self.get_native()
            surface = native.get_surface() if native is not None else None
            if surface is not None:
                scale = float(surface.get_scale())
                if scale > 0:
                    return scale
        except Exception:
            pass
        return float(self.get_scale_factor() or 1)

    def _gdk(self, color):
        r, g, b, a = color
        return Gdk.RGBA(r, g, b, a)

    def _rect_tex(self, color, x, y, w, h):
        return self._gdk(color), Graphene.Rect().init(x, y, w, h)

    def _append_rect(self, snap, x, y, w, h, color):
        snap.append_color(self._gdk(color), Graphene.Rect().init(x, y, w, h))

    def _append_outline(self, snap, x, y, w, h, line_w, color):
        # Cairo strokes are centred on the path; Gsk border nodes draw inward
        # from their outline, so expand the rect by half the line width.
        rr = Gsk.RoundedRect()
        rr.init_from_rect(Graphene.Rect().init(x - line_w / 2.0, y - line_w / 2.0,
                                               w + line_w, h + line_w), 0.0)
        col = self._gdk(color)
        snap.append_border(rr, [line_w, line_w, line_w, line_w], [col, col, col, col])

    def _cairo_surface_texture(self, surface):
        surface.flush()
        data = bytes(surface.get_data())
        w = surface.get_width()
        h = surface.get_height()
        tex = Gdk.MemoryTexture.new(
            w, h, Gdk.MemoryFormat.B8G8R8A8_PREMULTIPLIED,
            GLib.Bytes.new(data), surface.get_stride())
        return tex

    def _text_metrics(self, text, size):
        surf = cairo.ImageSurface(cairo.FORMAT_ARGB32, 1, 1)
        cr = cairo.Context(surf)
        cr.set_font_size(size)
        return cr.text_extents(text)

    def _text_texture(self, text, size, color, scale, ext=None):
        key = ("t", text, size, color, round(scale, 4))
        cached = self._overlay_tex_cache.get(key)
        if cached is not None:
            return cached
        if ext is None:
            ext = self._text_metrics(text, size)
        pad_dev = max(1, int(math.ceil(scale)))
        pad_log = pad_dev / scale
        lw = max(1.0, ext.width) + 2 * pad_log
        lh = max(1.0, ext.height) + 2 * pad_log
        pw = max(1, int(math.ceil(lw * scale)))
        ph = max(1, int(math.ceil(lh * scale)))
        surf = cairo.ImageSurface(cairo.FORMAT_ARGB32, pw, ph)
        cr = cairo.Context(surf)
        cr.set_source_rgba(*color)
        cr.set_font_size(size)
        cr.scale(scale, scale)
        cr.move_to(pad_log - ext.x_bearing, pad_log - ext.y_bearing)
        cr.show_text(text)
        tex = self._cairo_surface_texture(surf)
        val = (tex, ext.x_bearing - pad_log, ext.y_bearing - pad_log,
               pw / scale, ph / scale)
        self._overlay_tex_cache[key] = val
        return val

    def _append_text(self, snap, text, x, y, size, color, scale, ext=None):
        tex, xoff, yoff, w, h = self._text_texture(text, size, color, scale, ext=ext)
        snap.append_texture(tex, Graphene.Rect().init(x + xoff, y + yoff, w, h))

    def _circle_texture(self, radius, color, scale):
        key = ("c", radius, color, round(scale, 4))
        cached = self._overlay_tex_cache.get(key)
        if cached is not None:
            return cached
        pad_dev = max(1, int(math.ceil(scale)))
        pad_log = pad_dev / scale
        lw = 2 * radius + 2 * pad_log
        pw = max(1, int(math.ceil(lw * scale)))
        ph = pw
        surf = cairo.ImageSurface(cairo.FORMAT_ARGB32, pw, ph)
        cr = cairo.Context(surf)
        cr.set_source_rgba(*color)
        cr.scale(scale, scale)
        cr.arc(pad_log + radius, pad_log + radius, radius, 0, 2 * math.pi)
        cr.fill()
        tex = self._cairo_surface_texture(surf)
        val = (tex, -radius - pad_log, -radius - pad_log, pw / scale, ph / scale)
        self._overlay_tex_cache[key] = val
        return val

    def _append_circle(self, snap, cx, cy, radius, color, scale):
        tex, xoff, yoff, w, h = self._circle_texture(radius, color, scale)
        snap.append_texture(tex, Graphene.Rect().init(cx + xoff, cy + yoff, w, h))

    def _rebuild_overlay(self, width, height, scale):
        self._overlay_size = (width, height)
        self._overlay_scale = scale
        self._overlay_dirty = False
        snap = Gtk.Snapshot()

        # Monitor outlines, headers and names
        for name, geo in self.app.monitor_geometry.items():
            mx, my, mw, mh = self.logic.canvas_to_widget(
                geo["x"], geo["y"], geo["w"], geo["h"], width, height)
            self._append_outline(snap, mx, my, mw, mh, 2.0, (1, 1, 1, 0.1))
            header_h = (20 / geo["h"]) * mh if geo["h"] > 0 else 20
            self._append_rect(snap, mx, my, mw, header_h, (1, 1, 1, 0.15))
            self._append_text(snap, name, mx + 4, my + min(16, header_h - 2),
                              12, (1, 1, 1, 0.6), scale)

        # Layer boxes and badges, bottom of the stack first so index 0 (top)
        # draws last; badge numbers are stack positions.
        layers = self.app.config["layers"]
        for i in range(len(layers) - 1, -1, -1):
            layer = layers[i]
            if not layer["image"]:
                continue
            lx, ly, lw, lh = self.logic.canvas_to_widget(
                layer["x"], layer["y"], layer["w"], layer["h"], width, height)
            if i == self.selected_layer:
                self._append_outline(snap, lx, ly, lw, lh, 2.0, (1, 0.8, 0, 1.0))
            else:
                self._append_outline(snap, lx, ly, lw, lh, 1.0, (1, 1, 1, 0.5))
            self._append_circle(snap, lx + lw - 15, ly + 15, 12, (0, 0, 0, 0.8), scale)
            self._append_text(snap, str(i + 1), lx + lw - 19, ly + 19,
                              12, (1, 1, 1, 1), scale)
        # Selected handles stay on top of every layer box.
        sel = self.selected_layer
        if 0 <= sel < len(layers) and layers[sel]["image"]:
            layer = layers[sel]
            lx, ly, lw, lh = self.logic.canvas_to_widget(
                layer["x"], layer["y"], layer["w"], layer["h"], width, height)
            for hx, hy in [(lx, ly), (lx + lw, ly), (lx, ly + lh), (lx + lw, ly + lh)]:
                self._append_circle(snap, hx, hy, 4, (1, 1, 1, 1), scale)

        if self.hint:
            ext = self._text_metrics(self.hint, 16)
            x = (width - ext.width) / 2 - ext.x_bearing
            y = (height - ext.height) / 2 - ext.y_bearing
            self._append_text(snap, self.hint, x, y, 16, (1, 1, 1, 0.75), scale, ext=ext)

        self._overlay_node = snap.to_node()

    def do_snapshot(self, snapshot):
        width = self.get_width()
        height = self.get_height()
        if width <= 0 or height <= 0:
            return
        snapshot.push_clip(Graphene.Rect().init(0, 0, width, height))
        if self._frame_texture is not None:
            snapshot.append_color(Gdk.RGBA(0, 0, 0, 1), Graphene.Rect().init(0, 0, width, height))
            x, y, w, h = self.logic.canvas_to_widget(
                self.logic.min_x, self.logic.min_y, self.logic.width, self.logic.height,
                width, height)
            snapshot.append_texture(self._frame_texture, Graphene.Rect().init(x, y, w, h))
        else:
            snapshot.append_color(Gdk.RGBA(0.1, 0.1, 0.1, 1),
                                  Graphene.Rect().init(0, 0, width, height))
        scale = self._render_scale()
        if (self._overlay_dirty or self._overlay_node is None or
                self._overlay_size != (width, height) or self._overlay_scale != scale):
            self._rebuild_overlay(width, height, scale)
        if self._overlay_node is not None:
            snapshot.append_node(self._overlay_node)
        snapshot.pop()

    def on_click(self, gesture, n_press, x, y):
        _, new_selection = self.logic.hit_test(
            x, y, self.get_width(), self.get_height(), 
            self.app.config["layers"], self.selected_layer
        )
        
        if new_selection != self.selected_layer:
            self.selected_layer = new_selection
            self.on_layer_selected(self.selected_layer)
            self.queue_draw()
            
    def on_scroll(self, controller, dx, dy):
        if dy < 0:
            self.logic.zoom *= 1.1
        else:
            self.logic.zoom *= 0.9
        # Clamp zoom to sensible limits (10% to 1000%)
        self.logic.zoom = max(0.1, min(10.0, self.logic.zoom))
        self.queue_draw()
        return True
        
    def on_mid_drag_begin(self, gesture, x, y):
        self.drag_mode = DragMode.PAN
        self.drag_pan_start = (self.logic.pan_x, self.logic.pan_y)
        self.dragged_monitor = None
        self.drag_layer_start = None

    def on_drag_begin(self, gesture, x, y):
        self.dragged_monitor = None
        self.drag_monitor_start = None
        self.drag_mode = DragMode.NONE
        self.drag_layer_idx = -1
        
        # 1. Check if we clicked a monitor header (top 20mm)
        if not self.app.config.get("lock_monitors", False):
            cx, cy = self.logic.widget_to_canvas(x, y, self.get_width(), self.get_height())
            for name, m in self.app.monitor_geometry.items():
                if m["x"] <= cx <= m["x"] + m["w"] and m["y"] <= cy <= m["y"] + 20:
                    self.dragged_monitor = name
                    self.drag_monitor_start = {"x": m["x"], "y": m["y"]}
                    self._frozen_scale = self.logic.get_transform(self.get_width(), self.get_height())[0]
                    return
                
        # 2. Otherwise, check layer dragging
        if not self.app.config.get("lock_layers", False):
            self.drag_mode, idx = self.logic.hit_test(
                x, y, self.get_width(), self.get_height(), 
                self.app.config["layers"], self.selected_layer
            )
            if self.drag_mode != DragMode.NONE:
                self.drag_layer_idx = idx
                self.drag_layer_start = copy.deepcopy(self.app.config["layers"][idx])
                return

        # 3. Fallback: pan on empty space (or if locked)
        self.drag_mode = DragMode.PAN
        self.drag_pan_start = (self.logic.pan_x, self.logic.pan_y)

    def on_drag_update(self, gesture, dx, dy):
        if self.drag_mode == DragMode.PAN:
            self.logic.pan_x = self.drag_pan_start[0] + dx
            self.logic.pan_y = self.drag_pan_start[1] + dy
            self.queue_draw()
            return
        if self.dragged_monitor:
            if self._frozen_scale > 0:
                m = self.app.monitor_geometry[self.dragged_monitor]
                m["x"] = self.drag_monitor_start["x"] + dx / self._frozen_scale
                m["y"] = self.drag_monitor_start["y"] + dy / self._frozen_scale
                self.queue_draw()
            return
            
        if self.drag_mode == DragMode.NONE or self.drag_layer_idx < 0 or not self.drag_layer_start: 
            return

        state = gesture.get_current_event_state()
        shift = (state & Gdk.ModifierType.SHIFT_MASK) != 0

        new_layer = self.logic.apply_drag(
            self.drag_mode, self.drag_layer_start, dx, dy,
            self.get_width(), self.get_height(), shift
        )
        
        self.app.config["layers"][self.drag_layer_idx].update(new_layer)
        self.app.update_shader()
        self.app.sync_sliders()
        self.queue_draw()

    def on_drag_end(self, gesture, dx, dy):
        self.drag_mode = DragMode.NONE
        self.drag_layer_start = None
        self.drag_layer_idx = -1
        if self.dragged_monitor:
            self.dragged_monitor = None
            self.logic.update_bounds()
            self.app.update_shader()
            self.queue_draw()
            
class AsciiscapeApp(Gtk.Application):
    def __init__(self):
        super().__init__(application_id="com.asciiscape.frontend")
        self.process = None
        self.stderr_file = None
        self.config = {}
        self.manifest = None
        self.migration_report = None
        self.paused_monitors = set()
        self._updating_ui = False
        self._shader_timer_id = 0
        self.preview_manager = None
        self.win = None
        self._preview_visibility_timer_id = 0
        self._preview_active = False
        self._fullscreen_timer_id = 0
        self.widgets = {}
        self.engine_widgets = {}
        self.layer_rows = {}
        self.layer_row_summary_labels = {}
        self.layer_list = None
        self.selected_node = "layer"
        self.selected_layer_idx = 0
        self.selected_module_idx = -1
        self._module_row_labels = []
        self._editor_holder = None
        self._effects_holder = None
        self._add_popover = None
        self._editor_labels = {}
        self.setup_paned = None
        self.outer_paned = None
        self.upper_paned = None
        self._clamping_paneds = False
        self._layout_timer_id = 0
        self._setup_sized = False
        self._outer_sized = False
        self._upper_sized = False
        self._bypass = False
        self.auto_depth_controller = None
        self._depth_queue = None
        self._depth_worker_thread = None

        self.monitor_names = []
        self.monitor_geometry = {}
        # Compositor-agnostic monitor geometry. `asciiscape-engine
        # --print-layout` (Wayland registry -> mm layout) is the primary source;
        # hyprctl is only an optional extra (fallback/enrichment when Hyprland is
        # present); Virtual is the last resort.
        self._hyprctl_ok = bool(shutil.which("hyprctl")) and bool(os.environ.get("HYPRLAND_INSTANCE_SIGNATURE"))
        try:
            out = subprocess.check_output([ENGINE_PATH, "--print-layout"], stderr=subprocess.DEVNULL,
                                          text=True, timeout=5)
            self.monitor_geometry = parse_print_layout(out)
        except Exception:
            self.monitor_geometry = {}
        if self._hyprctl_ok:
            try:
                out = subprocess.check_output(["hyprctl", "monitors", "-j"], stderr=subprocess.DEVNULL,
                                              text=True, timeout=5)
                monitors = json.loads(out)
                if not self.monitor_geometry and monitors:
                    sorted_mons = sorted(monitors, key=lambda m: m.get("x", 0))
                    curr_x = 0
                    for m in sorted_mons:
                        w_mm = float(m.get("physicalWidth", m.get("width", 1920) * 0.25))
                        h_mm = float(m.get("physicalHeight", m.get("height", 1080) * 0.25))
                        if int(m.get("transform", 0)) % 2 != 0:
                            w_mm, h_mm = h_mm, w_mm
                        self.monitor_geometry[m["name"]] = {"x": curr_x, "y": 0, "w": w_mm,
                                                            "h": h_mm, "id": -1}
                        curr_x += w_mm
                elif monitors:
                    # optional extra: add any Hyprland monitor missing from engine output
                    right = max((g["x"] + g["w"] for g in self.monitor_geometry.values()), default=0.0)
                    for m in monitors:
                        name = m.get("name")
                        if name and name not in self.monitor_geometry:
                            w_mm = float(m.get("physicalWidth", m.get("width", 1920) * 0.25))
                            h_mm = float(m.get("physicalHeight", m.get("height", 1080) * 0.25))
                            if int(m.get("transform", 0)) % 2 != 0:
                                w_mm, h_mm = h_mm, w_mm
                            self.monitor_geometry[name] = {"x": right, "y": 0.0, "w": w_mm,
                                                           "h": h_mm, "id": -1}
                            right += w_mm
            except Exception:
                pass
        if not self.monitor_geometry:
            self.monitor_geometry = {"Virtual": {"x": 0.0, "y": 0.0, "w": 1920.0, "h": 1080.0, "id": -1}}
        self.monitor_names = list(self.monitor_geometry.keys())
        self.load_config()

    # ---- config / persistence -----------------------------------------------------------

    def _load_manifest_safe(self):
        try:
            return load_manifest(LIB_PATH)
        except Exception as e:
            print(f"Manifest load failed: {e}", file=sys.stderr)
            return {"raw": {"modules": [], "fixed": []}, "modules": [], "modules_by_id": {}, "fixed": []}

    def load_config(self):
        self.manifest = self._load_manifest_safe()
        raw = {}
        engine = {}
        if os.path.exists(CONFIG_FILE):
            try:
                with open(CONFIG_FILE, "r") as f:
                    raw = json.load(f)
            except Exception:
                raw = {}
        if os.path.exists(ENGINE_CFG):
            try:
                with open(ENGINE_CFG, "r") as f:
                    engine = json.load(f)
            except Exception:
                engine = {}
        cfg, report = migrate_config(raw, self.manifest)
        for k in ("fps", "idle_fps", "quality", "pointer", "speed", "clicks"):
            if k not in raw and k in engine:
                cfg[k] = engine[k]
        self.config = cfg
        self.migration_report = report
        if report.get("unknown_keys"):
            print(f"Config ignored unknown keys: {report['unknown_keys']}", file=sys.stderr)
        ensure_layer_ids(self.config.get("layers", []))
        if "monitor_layout" in self.config:
            for name, layout in self.config["monitor_layout"].items():
                if name in self.monitor_geometry:
                    self.monitor_geometry[name]["x"] = layout["x"]
                    self.monitor_geometry[name]["y"] = layout["y"]
        if "monitor_layout" in raw and "monitor_layout" not in self.config:
            for name, layout in raw["monitor_layout"].items():
                if name in self.monitor_geometry:
                    self.monitor_geometry[name]["x"] = layout["x"]
                    self.monitor_geometry[name]["y"] = layout["y"]

    def save_config(self):
        ensure_layer_ids(self.config.get("layers", []))
        self.config["config_version"] = CONFIG_VERSION
        self.config["monitor_layout"] = {name: {"x": m["x"], "y": m["y"]} for name, m in self.monitor_geometry.items()}
        try:
            self._atomic_json(CONFIG_FILE, self.config, indent=4)
        except OSError as e:
            print(f"save_config failed: {e}", file=sys.stderr)

    def _atomic_json(self, path, obj, indent=None):
        os.makedirs(os.path.dirname(path), exist_ok=True)
        tmp = path + ".tmp"
        with open(tmp, "w") as f:
            json.dump(obj, f, indent=indent)
        os.replace(tmp, path)

    def _get_spec_dict(self):
        ensure_layer_ids(self.config.get("layers", []))
        return emit_stack_spec(self.config, self.monitor_geometry, self.manifest)

    def _write_engine_json(self):
        data = {
            "fps": float(self.config.get("fps", 24)), "idleFps": float(self.config.get("idle_fps", 12)),
            "quality": float(self.config.get("quality", 1.0)), "pointer": float(self.config.get("pointer", 1.0)),
            "speed": float(self.config.get("speed", 1.0)), "clicks": bool(self.config.get("clicks", False)),
        }
        try:
            self._atomic_json(ENGINE_CFG, data, indent=2)
        except OSError as e:
            print(f"engine.json write failed: {e}", file=sys.stderr)

    def update_shader(self):
        if self._updating_ui:
            return
        if self._shader_timer_id:
            GLib.source_remove(self._shader_timer_id)
        self._shader_timer_id = GLib.timeout_add(150, self._flush_shader)

    def _flush_shader(self):
        self._shader_timer_id = 0
        self.save_config()
        self._write_engine_json()
        try:
            spec = self._get_spec_dict()
            self._atomic_json(SPEC_PATH, spec, indent=None)
        except OSError as e:
            print(f"spec write failed: {e}", file=sys.stderr)
        return False

    def sync_sliders(self):
        self._sync_engine_widgets()

    # ---- selection and helpers ----------------------------------------------------------

    def _layer_index_by_id(self, layer_id):
        for i, layer in enumerate(self.config.get("layers", [])):
            if layer.get("id") == layer_id:
                return i
        return -1

    def _layer_by_id(self, layer_id):
        i = self._layer_index_by_id(layer_id)
        return self.config["layers"][i] if i >= 0 else None

    def _selected_layer(self):
        layers = self.config.get("layers", [])
        if self.selected_node == "layer" and 0 <= self.selected_layer_idx < len(layers):
            return layers[self.selected_layer_idx]
        return None

    def _node_modules(self):
        if self.selected_node == "master":
            return self.config["master"]["modules"]
        layer = self._selected_layer()
        if layer is None:
            return []
        return layer.setdefault("modules", [])

    def _node_scope(self):
        return "master" if self.selected_node == "master" else "layer"

    def _selected_module(self):
        mods = self._node_modules()
        if 0 <= self.selected_module_idx < len(mods):
            return mods[self.selected_module_idx]
        return None

    def _update_layer_by_id(self, layer_id, updates):
        layer = self._layer_by_id(layer_id)
        if layer is None:
            return False
        layer.update(updates)
        return True

    def select_node(self, kind, layer_idx=None, module_idx=-1):
        if kind == "master":
            self.selected_node = "master"
            self.selected_layer_idx = -1
            if getattr(self, "canvas", None) is not None:
                self.canvas.selected_layer = -1
        else:
            layers = self.config.get("layers", [])
            idx = layer_idx if layer_idx is not None else 0
            idx = max(0, min(len(layers) - 1, int(idx)))
            self.selected_node = "layer"
            self.selected_layer_idx = idx
            if getattr(self, "canvas", None) is not None:
                self.canvas.selected_layer = idx
        self.selected_module_idx = module_idx
        self._sync_layer_list_selection()
        if getattr(self, "canvas", None) is not None:
            self.canvas.queue_draw()
        self._update_layer_order_buttons()
        self._rebuild_effects_stack()
        self._rebuild_editor()

    def _sync_layer_list_selection(self):
        if self.layer_list is None:
            return
        was = self._updating_ui
        self._updating_ui = True
        try:
            self.layer_list.unselect_all()
            row = None
            for r, info in self.layer_rows.items():
                if self.selected_node == "master" and info == ("master", None):
                    row = r
                elif self.selected_node == "layer" and info[0] == "layer":
                    layer = self._selected_layer()
                    if layer is not None and info[1] == layer.get("id"):
                        row = r
            if row is not None:
                self.layer_list.select_row(row)
        finally:
            self._updating_ui = was

    # ---- generic control builders -------------------------------------------------------

    @staticmethod
    def _hex_to_rgba(value, fallback="#ffffff"):
        rgba = Gdk.RGBA()
        if not rgba.parse(str(value)):
            rgba.parse(fallback)
        return rgba

    @staticmethod
    def _rgba_to_hex(rgba):
        return '#{:02x}{:02x}{:02x}'.format(
            int(max(0, min(1, rgba.red)) * 255),
            int(max(0, min(1, rgba.green)) * 255),
            int(max(0, min(1, rgba.blue)) * 255))

    def _labeled(self, label, widget, width=20):
        box = Gtk.Box(orientation=Gtk.Orientation.HORIZONTAL, spacing=8)
        lbl = Gtk.Label(label=label, width_chars=width, halign=Gtk.Align.START)
        lbl.set_hexpand(False)
        widget.set_hexpand(True)
        box.append(lbl); box.append(widget)
        return box

    @staticmethod
    def _control_label(text):
        lbl = Gtk.Label(label=text, halign=Gtk.Align.START)
        lbl.set_ellipsize(Pango.EllipsizeMode.END)
        lbl.set_max_width_chars(20)
        return lbl

    @staticmethod
    def _action_row(buttons):
        flow = Gtk.FlowBox()
        flow.set_selection_mode(Gtk.SelectionMode.NONE)
        flow.set_column_spacing(6)
        flow.set_row_spacing(6)
        flow.set_max_children_per_line(max(1, len(buttons)))
        flow.set_homogeneous(False)
        flow.set_halign(Gtk.Align.START)
        for b in buttons:
            flow.append(b)
        return flow

    @staticmethod
    def _file_label(path, empty_text):
        lbl = Gtk.Label(label=os.path.basename(path) if path else empty_text,
                        halign=Gtk.Align.START, hexpand=True, xalign=0.0,
                        ellipsize=Pango.EllipsizeMode.MIDDLE)
        lbl.set_tooltip_text(path if path else None)
        return lbl

    def _slider_control(self, label, lo, hi, step, value, on_change, digits=None, default=None):
        lo = float(lo); hi = float(hi); step = float(step)
        if default is None:
            default = float(value)
        default = float(default)
        box = Gtk.Box(orientation=Gtk.Orientation.HORIZONTAL, spacing=8)
        lbl = self._control_label(label)
        scale = Gtk.Scale.new_with_range(Gtk.Orientation.HORIZONTAL, lo, hi, step)
        scale.set_value(float(value))
        scale.set_hexpand(True)
        scale.set_draw_value(False)
        if digits is None:
            digits = 0 if step >= 1 else (3 if step < 0.01 else 2)
        vlabel = Gtk.Label(label=self._fmt_val(value, digits), width_chars=7, halign=Gtk.Align.END)
        reset = Gtk.Button.new_from_icon_name("view-refresh-symbolic")
        reset.add_css_class("flat")
        reset.set_tooltip_text("Reset to default")
        reset.set_valign(Gtk.Align.CENTER)
        reset.set_size_request(24, 24)
        state = {"busy": False, "last": float(value)}

        def refresh_default_state(v):
            reset.set_sensitive(not slider_at_default(v, default, step))

        def on_scale(w):
            v = float(w.get_value())
            if self._updating_ui or state["busy"]:
                if self._updating_ui:
                    state["last"] = v
                vlabel.set_text(self._fmt_val(v, digits))
                refresh_default_state(v)
                return
            # User interaction only: quantize to the declared step grid and
            # snap to exact 0 within two steps when the range spans 0.
            sv = snap_slider_value(v, lo, hi, step)
            if abs(sv - v) > 1e-12:
                state["busy"] = True
                try:
                    w.set_value(sv)
                finally:
                    state["busy"] = False
            vlabel.set_text(self._fmt_val(sv, digits))
            refresh_default_state(sv)
            if abs(sv - state["last"]) <= 1e-12:
                return
            state["last"] = sv
            on_change(sv)

        def on_reset(btn):
            if self._updating_ui:
                return
            d = default
            state["busy"] = True
            try:
                scale.set_value(d)
            finally:
                state["busy"] = False
            vlabel.set_text(self._fmt_val(d, digits))
            refresh_default_state(d)
            if abs(d - state["last"]) > 1e-12:
                state["last"] = d
                on_change(d)

        scale.connect("value-changed", on_scale)
        reset.connect("clicked", on_reset)
        scale._reset_button = reset
        scale._slider_default = default
        scale._slider_label = label
        refresh_default_state(float(value))
        box.append(lbl); box.append(scale); box.append(vlabel); box.append(reset)
        return box, scale, vlabel

    @staticmethod
    def _fmt_val(v, digits):
        try:
            return f"{float(v):.{digits}f}"
        except Exception:
            return str(v)

    def _switch_control(self, label, value, on_change):
        box = Gtk.Box(orientation=Gtk.Orientation.HORIZONTAL, spacing=8)
        lbl = self._control_label(label)
        sw = Gtk.Switch()
        sw.set_active(bool(value))
        sw.set_halign(Gtk.Align.START)
        def on_toggle(w, p):
            if self._updating_ui:
                return
            on_change(bool(w.get_active()))
        sw.connect("notify::active", on_toggle)
        box.append(lbl); box.append(sw)
        return box, sw

    def _color_control(self, label, value, on_change):
        box = Gtk.Box(orientation=Gtk.Orientation.HORIZONTAL, spacing=8)
        lbl = self._control_label(label)
        btn = Gtk.ColorDialogButton()
        dialog = Gtk.ColorDialog()
        dialog.set_with_alpha(False)
        btn.set_dialog(dialog)
        btn.set_rgba(self._hex_to_rgba(value))
        def on_rgba(b, p):
            if self._updating_ui:
                return
            on_change(self._rgba_to_hex(b.get_rgba()))
        btn.connect("notify::rgba", on_rgba)
        box.append(lbl); box.append(btn)
        return box, btn

    def _dropdown_control(self, label, options, selected_index, on_change):
        box = Gtk.Box(orientation=Gtk.Orientation.HORIZONTAL, spacing=8)
        lbl = self._control_label(label)
        dd = Gtk.DropDown.new_from_strings(options)
        dd.set_selected(int(selected_index) if 0 <= int(selected_index) < len(options) else 0)
        dd.set_hexpand(True)
        def on_sel(w, p):
            if self._updating_ui:
                return
            on_change(w.get_selected())
        dd.connect("notify::selected", on_sel)
        box.append(lbl); box.append(dd)
        return box, dd

    def _entry_control(self, label, value, on_change):
        box = Gtk.Box(orientation=Gtk.Orientation.HORIZONTAL, spacing=8)
        lbl = self._control_label(label)
        entry = Gtk.Entry()
        entry.set_text(str(value))
        entry.set_hexpand(True)
        def on_changed(w):
            if self._updating_ui:
                return
            on_change(w.get_text())
        entry.connect("changed", on_changed)
        box.append(lbl); box.append(entry)
        return box, entry

    # ---- config-bound controls for the Engine tab ---------------------------------------

    def _global_default(self, key):
        if key in PRESENTATION_DEFAULTS:
            return PRESENTATION_DEFAULTS[key]
        return ENGINE_DEFAULTS.get(key, 0)

    def _cfg_slider(self, key, label, lo, hi, step):
        val = self.config.get(key, self._global_default(key))
        box, scale, _ = self._slider_control(label, lo, hi, step, val,
            lambda v, k=key: self._cfg_changed(k, v),
            default=self._global_default(key))
        self.engine_widgets[key] = scale
        return box

    def _cfg_switch(self, key, label):
        val = self.config.get(key, self._global_default(key))
        box, sw = self._switch_control(label, val, lambda v, k=key: self._cfg_changed(k, v))
        self.engine_widgets[key] = sw
        return box

    def _cfg_entry(self, key, label):
        val = self.config.get(key, self._global_default(key))
        box, entry = self._entry_control(label, val, lambda v, k=key: self._cfg_changed(k, v))
        self.engine_widgets[key] = entry
        return box

    def _cfg_color(self, key, label):
        val = self.config.get(key, self._global_default(key))
        box, btn = self._color_control(label, val, lambda v, k=key: self._cfg_changed(k, v))
        self.engine_widgets[key] = btn
        return box

    def _cfg_dropdown(self, key, label, options):
        val = int(self.config.get(key, self._global_default(key)))
        box, dd = self._dropdown_control(label, options, val, lambda v, k=key: self._cfg_changed(k, v))
        self.engine_widgets[key] = dd
        return box

    def _cfg_changed(self, key, value):
        self.config[key] = value
        self.update_shader()

    def _sync_engine_widgets(self):
        if not hasattr(self, "engine_widgets"):
            return
        was = self._updating_ui
        self._updating_ui = True
        try:
            for key, w in self.engine_widgets.items():
                val = self.config.get(key, self._global_default(key))
                if isinstance(w, Gtk.Scale):
                    w.set_value(float(val))
                elif isinstance(w, Gtk.Switch):
                    w.set_active(bool(val))
                elif isinstance(w, Gtk.Entry):
                    w.set_text(str(val))
                elif isinstance(w, Gtk.DropDown):
                    w.set_selected(int(val))
                elif isinstance(w, Gtk.ColorDialogButton):
                    w.set_rgba(self._hex_to_rgba(val))
        finally:
            self._updating_ui = was

    # ---- layer stack pane ---------------------------------------------------------------

    def _layer_summary(self, layer):
        img = layer.get("image", "")
        mods = len(layer.get("modules", []))
        base = os.path.basename(img) if img else "(empty)"
        txt = f"{base} · {mods} mod{'s' if mods != 1 else ''}"
        try:
            infl = float(layer.get("inflate", 0.0))
        except (TypeError, ValueError):
            infl = 0.0
        if infl > 0.0:
            txt += f" · inflate {infl:.2f}"
        return txt

    def _refresh_layer_summaries(self):
        for lid, lbl in self.layer_row_summary_labels.items():
            layer = self._layer_by_id(lid)
            if layer is not None:
                lbl.set_text(self._layer_summary(layer))

    def _build_layer_list(self):
        lb = Gtk.ListBox()
        lb.set_selection_mode(Gtk.SelectionMode.SINGLE)
        lb.connect("row-selected", self._on_layer_row_selected)
        self.layer_rows = {}
        self.layer_row_summary_labels = {}
        layers = self.config.get("layers", [])
        for i, layer in enumerate(layers):
            lid = layer.get("id", "")
            row = Gtk.ListBoxRow()
            row._node_kind = "layer"
            row._layer_id = lid
            box = Gtk.Box(orientation=Gtk.Orientation.HORIZONTAL, spacing=8)
            box.set_margin_top(2); box.set_margin_bottom(2)
            box.set_margin_start(8); box.set_margin_end(8)
            pos_lbl = Gtk.Label(label=f"Layer {i + 1}" + (" · top" if i == 0 else ""), halign=Gtk.Align.START)
            summary = Gtk.Label(label=self._layer_summary(layer), halign=Gtk.Align.START,
                                hexpand=True, ellipsize=Pango.EllipsizeMode.MIDDLE)
            summary.add_css_class("dim-label")
            box.append(pos_lbl); box.append(summary)
            row.set_child(box)
            self._attach_layer_dnd(row, lid)
            lb.append(row)
            self.layer_rows[row] = ("layer", lid)
            self.layer_row_summary_labels[lid] = summary
        # Pinned Master row: selectable, never draggable.
        mrow = Gtk.ListBoxRow()
        mrow._node_kind = "master"
        mrow._layer_id = None
        mbox = Gtk.Box(orientation=Gtk.Orientation.HORIZONTAL, spacing=8)
        mbox.set_margin_top(5); mbox.set_margin_bottom(5)
        mbox.set_margin_start(8); mbox.set_margin_end(8)
        mlbl = Gtk.Label(label="Global Layer", halign=Gtk.Align.START)
        msum = Gtk.Label(label=f"{len(self.config['master']['modules'])} mods · pinned",
                         halign=Gtk.Align.START, hexpand=True)
        msum.add_css_class("dim-label")
        mbox.append(mlbl); mbox.append(msum)
        mrow.set_child(mbox)
        lb.append(mrow)
        self.layer_rows[mrow] = ("master", None)
        dst = Gtk.DropTarget.new(GObject.TYPE_STRING, Gdk.DragAction.MOVE)
        dst.connect("accept", lambda t, drop: True)
        dst.connect("drop", self._on_layer_list_drop)
        lb.add_controller(dst)
        return lb

    def _on_layer_list_drop(self, target, value, x, y):
        try:
            row = self.layer_list.get_row_at_y(int(y))
        except Exception:
            row = None
        if row is None:
            return False
        info = self.layer_rows.get(row)
        if not info or info[0] != "layer":
            return False
        return self._on_layer_drop(target, value, x, y, info[1])

    def _attach_layer_dnd(self, row, layer_id):
        src = Gtk.DragSource.new()
        src.set_actions(Gdk.DragAction.MOVE)
        def prepare(s, x, y, lid=layer_id):
            return Gdk.ContentProvider.new_for_value(GObject.Value(GObject.TYPE_STRING, lid))
        src.connect("prepare", prepare)
        src.set_propagation_phase(Gtk.PropagationPhase.CAPTURE)
        row.add_controller(src)

    def _on_layer_drop(self, target, value, x, y, target_layer_id):
        source_layer_id = str(value)
        if source_layer_id == target_layer_id:
            return True
        layers = self.config.get("layers", [])
        src_idx = self._layer_index_by_id(source_layer_id)
        dst_idx = self._layer_index_by_id(target_layer_id)
        if src_idx < 0 or dst_idx < 0:
            return False
        layer = layers.pop(src_idx)
        layers.insert(dst_idx, layer)
        ensure_layer_ids(layers)
        self.selected_node = "layer"
        self.selected_layer_idx = dst_idx
        self.selected_module_idx = -1
        if getattr(self, "canvas", None) is not None:
            self.canvas.selected_layer = dst_idx
        self._rebuild_layer_list()
        self._sync_layer_list_selection()
        self._rebuild_effects_stack()
        self._rebuild_editor()
        if getattr(self, "canvas", None) is not None:
            self.canvas.queue_draw()
        self.update_shader()
        return True

    def _rebuild_layer_list(self):
        if not hasattr(self, "layer_list_holder") or self.layer_list_holder is None:
            return
        ensure_layer_ids(self.config.get("layers", []))
        child = self.layer_list_holder.get_first_child()
        while child is not None:
            self.layer_list_holder.remove(child)
            child = self.layer_list_holder.get_first_child()
        self.layer_list = self._build_layer_list()
        self.layer_list_holder.append(self.layer_list)
        self._sync_layer_list_selection()

    def _on_layer_row_selected(self, listbox, row):
        if row is None or self._updating_ui:
            return
        info = self.layer_rows.get(row)
        if not info:
            return
        kind, lid = info
        if kind == "master":
            if self.selected_node != "master":
                self.select_node("master")
        else:
            idx = self._layer_index_by_id(lid)
            if idx >= 0 and (self.selected_node != "layer" or self.selected_layer_idx != idx):
                self.select_node("layer", idx)

    def on_canvas_layer_selected(self, idx):
        if idx >= 0:
            if self.selected_node != "layer" or self.selected_layer_idx != idx or self.selected_module_idx >= 0:
                self.select_node("layer", idx)
        else:
            if self.selected_node != "master":
                self.select_node("master")

    def _move_selected_layer(self, direction):
        if self.selected_node != "layer" or getattr(self, "canvas", None) is None:
            return
        new_idx = move_layer(self.config["layers"], self.selected_layer_idx, direction)
        if new_idx is None:
            return
        self.selected_layer_idx = new_idx
        self.canvas.selected_layer = new_idx
        self._rebuild_layer_list()
        self._sync_layer_list_selection()
        self._rebuild_effects_stack()
        self._rebuild_editor()
        self.canvas.queue_draw()
        self.update_shader()

    def on_move_layer_up(self, btn):
        self._move_selected_layer(-1)

    def on_move_layer_down(self, btn):
        self._move_selected_layer(1)

    # ---- effects stack pane -------------------------------------------------------------

    def _module_summary(self, inst):
        mid = inst.get("type", "")
        mdef = self.manifest["modules_by_id"].get(mid)
        if not mdef:
            return mid
        params = inst.get("params", {})
        parts = []
        for p in mdef["params"]:
            pid = p["id"]
            val = params.get(pid, p["default"])
            if p["type"] == "bool":
                if val:
                    parts.append(p["label"])
            elif p["type"] == "colour":
                parts.append(f"{p['label']}: {val}")
            elif p["type"] == "enum":
                lab = next((o["label"] for o in p["options"] if o["value"] == val), str(val))
                parts.append(f"{p['label']}: {lab}")
            else:
                parts.append(f"{p['label']}: {val:g}" if isinstance(val, (int, float)) else f"{p['label']}: {val}")
            if len(parts) >= 3:
                break
        return ", ".join(parts) if parts else "defaults"

    def _rebuild_effects_stack(self):
        if self._effects_holder is None:
            return
        child = self._effects_holder.get_first_child()
        while child is not None:
            self._effects_holder.remove(child)
            child = self._effects_holder.get_first_child()
        self._module_row_labels = []
        mods = self._node_modules()
        if not mods:
            hint = Gtk.Label(label="No effects on this node. Use “+ Add effect”.",
                             halign=Gtk.Align.START, wrap=True)
            hint.add_css_class("dim-label")
            self._effects_holder.append(hint)
            return
        for idx, inst in enumerate(mods):
            mid = inst.get("type", "")
            mdef = self.manifest["modules_by_id"].get(mid)
            label = mdef["label"] if mdef else mid
            row = Gtk.Box(orientation=Gtk.Orientation.HORIZONTAL, spacing=6)
            row.set_margin_top(3); row.set_margin_bottom(3)
            sw = Gtk.Switch()
            sw.set_active(bool(inst.get("enabled", True)))
            sw.set_valign(Gtk.Align.CENTER)
            sw.connect("notify::active", lambda w, p, i=idx: self._on_module_toggle(i, w.get_active()))
            btn = Gtk.Button()
            btn.add_css_class("flat")
            texts = Gtk.Box(orientation=Gtk.Orientation.VERTICAL, spacing=0)
            texts.set_hexpand(True)
            tl = Gtk.Label(label=label, halign=Gtk.Align.START, xalign=0.0, hexpand=True,
                           ellipsize=Pango.EllipsizeMode.END)
            tl.set_tooltip_text(label)
            summary = self._module_summary(inst)
            sl = Gtk.Label(label=summary, halign=Gtk.Align.START, xalign=0.0, hexpand=True,
                           ellipsize=Pango.EllipsizeMode.END)
            sl.set_tooltip_text(summary)
            sl.add_css_class("dim-label")
            texts.append(tl); texts.append(sl)
            btn.set_child(texts)
            btn.set_hexpand(True)
            if idx == self.selected_module_idx:
                btn.add_css_class("suggested-action")
            btn.connect("clicked", lambda b, i=idx: self._select_module(i))
            up = Gtk.Button(label="▲"); up.add_css_class("flat")
            up.set_tooltip_text("Move earlier")
            up.set_sensitive(idx > 0)
            up.connect("clicked", lambda b, i=idx: self._move_module(i, -1))
            dn = Gtk.Button(label="▼"); dn.add_css_class("flat")
            dn.set_tooltip_text("Move later")
            dn.set_sensitive(idx < len(mods) - 1)
            dn.connect("clicked", lambda b, i=idx: self._move_module(i, 1))
            rm = Gtk.Button(label="✕"); rm.add_css_class("flat")
            rm.set_tooltip_text("Remove")
            rm.connect("clicked", lambda b, i=idx: self._remove_module(i))
            row.append(sw); row.append(btn); row.append(up); row.append(dn); row.append(rm)
            self._effects_holder.append(row)
            self._module_row_labels.append((sl, idx))

    def _select_module(self, idx):
        self.selected_module_idx = idx
        self._rebuild_effects_stack()
        self._rebuild_editor()

    def _on_module_toggle(self, idx, active):
        mods = self._node_modules()
        if 0 <= idx < len(mods):
            if self._updating_ui:
                return
            mods[idx]["enabled"] = bool(active)
            self.update_shader()

    def _move_module(self, idx, direction):
        mods = self._node_modules()
        target = idx + direction
        if target < 0 or target >= len(mods):
            return
        mods[idx], mods[target] = mods[target], mods[idx]
        if self.selected_module_idx == idx:
            self.selected_module_idx = target
        elif self.selected_module_idx == target:
            self.selected_module_idx = idx
        self._rebuild_effects_stack()
        self._rebuild_editor()
        self.update_shader()

    def _remove_module(self, idx):
        mods = self._node_modules()
        if 0 <= idx < len(mods):
            mods.pop(idx)
            if self.selected_module_idx == idx:
                self.selected_module_idx = -1
            elif self.selected_module_idx > idx:
                self.selected_module_idx -= 1
            self._rebuild_effects_stack()
            self._rebuild_editor()
            self._refresh_layer_summaries()
            self.update_shader()

    def _add_module(self, module_id):
        mods = self._node_modules()
        inst = new_module_instance(self.manifest, module_id)
        mods.append(inst)
        self.selected_module_idx = len(mods) - 1
        self._rebuild_effects_stack()
        self._rebuild_editor()
        self._refresh_layer_summaries()
        self.update_shader()

    def _make_add_popover(self):
        pop = Gtk.Popover()
        box = Gtk.Box(orientation=Gtk.Orientation.VERTICAL, spacing=8)
        box.set_margin_top(8); box.set_margin_bottom(8)
        box.set_margin_start(8); box.set_margin_end(8)
        box.set_size_request(360, 420)
        search = Gtk.SearchEntry()
        search.set_placeholder_text("Filter effects…")
        box.append(search)
        scroll = Gtk.ScrolledWindow()
        scroll.set_vexpand(True)
        scroll.set_policy(Gtk.PolicyType.NEVER, Gtk.PolicyType.AUTOMATIC)
        listbox = Gtk.Box(orientation=Gtk.Orientation.VERTICAL, spacing=4)
        scroll.set_child(listbox)
        box.append(scroll)
        pop.set_child(box)
        def populate(*args):
            child = listbox.get_first_child()
            while child is not None:
                listbox.remove(child)
                child = listbox.get_first_child()
            query = search.get_text().strip().lower()
            scope = self._node_scope()
            categories = {}
            order = []
            for m in self.manifest["modules"]:
                if scope not in m.get("scopes", []):
                    continue
                hay = " ".join([m.get("label", ""), m.get("id", ""), m.get("category", ""),
                                m.get("description", "")] +
                               [p.get("label", "") for p in m.get("params", [])]).lower()
                if query and query not in hay:
                    continue
                cat = m.get("category", "Other")
                if cat not in categories:
                    categories[cat] = []
                    order.append(cat)
                categories[cat].append(m)
            if not order:
                lbl = Gtk.Label(label="No matching effects", halign=Gtk.Align.START)
                lbl.add_css_class("dim-label")
                listbox.append(lbl)
                return
            for cat in order:
                cat_lbl = Gtk.Label(label=cat, halign=Gtk.Align.START)
                cat_lbl.add_css_class("dim-label")
                listbox.append(cat_lbl)
                for m in categories[cat]:
                    btn = Gtk.Button()
                    btn.add_css_class("flat")
                    content = Gtk.Box(orientation=Gtk.Orientation.VERTICAL, spacing=0)
                    l1 = Gtk.Label(label=m.get("label", m["id"]), halign=Gtk.Align.START)
                    l2 = Gtk.Label(label=m.get("description", ""), halign=Gtk.Align.START,
                                   wrap=True, ellipsize=Pango.EllipsizeMode.END)
                    l2.add_css_class("dim-label")
                    content.append(l1); content.append(l2)
                    btn.set_child(content)
                    btn.connect("clicked", lambda b, mid=m["id"]: (self._add_module(mid), pop.popdown()))
                    listbox.append(btn)
        search.connect("search-changed", populate)
        pop.connect("show", populate)
        self._add_popover_populate = populate
        return pop

    # ---- effects editor pane ------------------------------------------------------------

    def _rebuild_editor(self):
        if self._editor_holder is None:
            return
        self._editor_labels = {}
        child = self._editor_holder.get_first_child()
        while child is not None:
            self._editor_holder.remove(child)
            child = self._editor_holder.get_first_child()
        if self.selected_module_idx >= 0 and self._selected_module() is not None:
            content = self._build_module_editor()
        elif self.selected_node == "master":
            content = self._build_master_editor()
        else:
            content = self._build_layer_editor()
        self._editor_holder.append(content)

    def _editor_section(self, title):
        lbl = Gtk.Label(label=title, halign=Gtk.Align.START)
        lbl.add_css_class("heading")
        return lbl

    def _build_layer_editor(self):
        layer = self._selected_layer()
        box = Gtk.Box(orientation=Gtk.Orientation.VERTICAL, spacing=8)
        box.set_margin_top(8); box.set_margin_bottom(8)
        box.set_margin_start(10); box.set_margin_end(10)
        if layer is None:
            box.append(Gtk.Label(label="Select a layer", halign=Gtk.Align.START))
            return box
        lid = layer.get("id", "")
        title = f"Layer {self.selected_layer_idx + 1} · {lid}"
        lbl = Gtk.Label(label=title, halign=Gtk.Align.START)
        lbl.add_css_class("heading")
        box.append(lbl)

        # Image input
        box.append(self._editor_section("Image"))
        img_lbl = self._file_label(layer.get("image", ""), "No image")
        self._editor_labels["image"] = img_lbl
        box.append(img_lbl)
        b_sel = Gtk.Button(label="Select Image")
        b_sel.connect("clicked", lambda b, l=lid: self.on_select_layer_image(b, l))
        b_clr = Gtk.Button(label="Clear")
        b_clr.add_css_class("destructive-action")
        b_clr.connect("clicked", lambda b, l=lid: self._clear_layer_image(l))
        box.append(self._action_row([b_sel, b_clr]))

        # Depth / parallax
        box.append(self._editor_section("Depth & Parallax"))
        dep_lbl = self._file_label(layer.get("depth_image", ""), "No depth")
        self._editor_labels["depth"] = dep_lbl
        box.append(dep_lbl)
        b_sd = Gtk.Button(label="Select Depth")
        b_sd.connect("clicked", lambda b, l=lid: self.on_select_layer_depth(b, l))
        b_gd = Gtk.Button(label="Generate Depth")
        b_gd.connect("clicked", lambda b, l=lid: self.on_generate_depth(b, l))
        b_ed = Gtk.Button(label="Export Template")
        b_ed.connect("clicked", lambda b, l=lid: self.on_export_layer_depth(b, l))
        b_cd = Gtk.Button(label="Clear")
        b_cd.add_css_class("destructive-action")
        b_cd.connect("clicked", lambda b, l=lid: self._clear_layer_depth(l))
        box.append(self._action_row([b_sd, b_gd, b_ed, b_cd]))
        box.append(self._layer_slider(lid, "parallax_str", "Parallax Strength", 0.0, 0.1, 0.001))
        box.append(self._layer_slider(lid, "inflate", "Inflate (Bass)", 0.0, 1.0, 0.01))

        # Transform
        box.append(self._editor_section("Transform"))
        box.append(self._layer_slider(lid, "zoom", "Zoom", 1.0, 3.0, 0.01))
        box.append(self._layer_slider(lid, "pan_x", "Pan X", -1.0, 1.0, 0.01))
        box.append(self._layer_slider(lid, "pan_y", "Pan Y", -1.0, 1.0, 0.01))
        # Rotation is stored in radians; convert at the UI boundary only.
        rot_box, rot_scale, _ = self._slider_control(
            "Rotation (deg)", -180.0, 180.0, 1.0,
            math.degrees(float(layer.get("rotation", 0.0))),
            lambda v, l=lid: self._set_layer_value(l, "rotation", math.radians(float(v))),
            digits=0, default=math.degrees(float(LAYER_DEFAULTS.get("rotation", 0.0))))
        box.append(rot_box)

        # Output
        box.append(self._editor_section("Output"))
        blend_box, _ = self._dropdown_control(
            "Blend Mode", BLEND_LABELS, int(layer.get("blend", 0)),
            lambda v, l=lid: self._set_layer_value(l, "blend", int(v)))
        box.append(blend_box)
        box.append(self._layer_slider(lid, "opacity", "Opacity", 0.0, 1.0, 0.01))

        # Colour adjustments
        box.append(self._editor_section("Colour Adjustments"))
        box.append(self._layer_slider(lid, "brightness", "Brightness", 0.0, 2.0, 0.05))
        box.append(self._layer_slider(lid, "contrast", "Contrast", 0.0, 3.0, 0.05))
        box.append(self._layer_slider(lid, "saturation", "Saturation", 0.0, 3.0, 0.05))
        box.append(self._layer_slider(lid, "gamma", "Gamma", 0.1, 3.0, 0.01))
        box.append(self._layer_slider(lid, "hue_shift", "Hue Shift", -180.0, 180.0, 1.0))
        inv_box, _ = self._switch_control("Invert Colors", bool(layer.get("invert", False)),
            lambda v, l=lid: self._set_layer_value(l, "invert", bool(v)))
        box.append(inv_box)
        duo_box, _ = self._switch_control("Duotone", bool(layer.get("duotone_enabled", False)),
            lambda v, l=lid: self._set_layer_value(l, "duotone_enabled", bool(v)))
        box.append(duo_box)
        c1_box, _ = self._color_control("Duotone Shadow", layer.get("duotone_shadow_hex", "#000000"),
            lambda v, l=lid: self._set_layer_value(l, "duotone_shadow_hex", v))
        c2_box, _ = self._color_control("Duotone High", layer.get("duotone_high_hex", "#ffffff"),
            lambda v, l=lid: self._set_layer_value(l, "duotone_high_hex", v))
        box.append(c1_box); box.append(c2_box)
        box.append(self._layer_slider(lid, "duotone_intensity", "Duotone Intensity", 0.0, 1.0, 0.01))
        return self._editor_scroll(box)

    @staticmethod
    def _editor_scroll(box):
        scroll = Gtk.ScrolledWindow()
        scroll.set_policy(Gtk.PolicyType.NEVER, Gtk.PolicyType.ALWAYS)
        scroll.set_overlay_scrolling(False)
        scroll.set_vexpand(True)
        scroll.set_hexpand(True)
        scroll.set_child(box)
        return scroll

    def _layer_slider(self, lid, key, label, lo, hi, step):
        layer = self._layer_by_id(lid)
        val = layer.get(key, LAYER_DEFAULTS.get(key, lo)) if layer else lo
        box, _scale, _lbl = self._slider_control(
            label, lo, hi, step, val,
            lambda v, l=lid, k=key: self._set_layer_value(l, k, float(v)),
            default=float(LAYER_DEFAULTS.get(key, lo)))
        return box

    def _set_layer_value(self, lid, key, value):
        layer = self._layer_by_id(lid)
        if layer is None:
            return
        layer[key] = value
        self.update_shader()

    def _clear_layer_image(self, lid):
        layer = self._layer_by_id(lid)
        if layer is None:
            return
        self._get_auto_depth_controller().cancel(lid)
        set_layer_image(layer, "")
        layer["depth_image"] = ""
        lbl = self._editor_labels.get("image")
        if lbl is not None:
            lbl.set_text("No image")
            lbl.set_tooltip_text(None)
        dlbl = self._editor_labels.get("depth")
        if dlbl is not None:
            dlbl.set_text("No depth")
            dlbl.set_tooltip_text(None)
        self._refresh_layer_summaries()
        self.update_shader()
        self.canvas.queue_draw()

    def _clear_layer_depth(self, lid):
        self._get_auto_depth_controller().cancel(lid)
        if not self._update_layer_by_id(lid, {"depth_image": ""}):
            return
        lbl = self._editor_labels.get("depth")
        if lbl is not None:
            lbl.set_text("No depth")
            lbl.set_tooltip_text(None)
        self.update_shader()
        self.canvas.queue_draw()

    def _build_master_editor(self):
        box = Gtk.Box(orientation=Gtk.Orientation.VERTICAL, spacing=8)
        box.set_margin_top(8); box.set_margin_bottom(8)
        box.set_margin_start(10); box.set_margin_end(10)
        lbl = Gtk.Label(label="Global Layer", halign=Gtk.Align.START)
        lbl.add_css_class("heading")
        box.append(lbl)
        par = self.config.get("stack", {}).get("parallax_enabled", True)
        pbox, _ = self._switch_control("Global Parallax", bool(par),
            lambda v: self._set_parallax(bool(v)))
        box.append(pbox)
        ad = bool(self.config.get("auto_depth", True))
        adbox, _ = self._switch_control("Auto-generate Depth Maps", ad,
            lambda v: self._set_auto_depth(bool(v)))
        box.append(adbox)
        fixed = self.config["master"].setdefault("fixed", {})
        group_titles = {"cursor": "Cursor Warp", "ripple": "Click Ripples"}
        last_group = None
        for f in self.manifest["fixed"]:
            grp = f.get("group", "")
            if grp and grp != last_group:
                box.append(self._editor_section(group_titles.get(grp, grp.title())))
                last_group = grp
            fid = f["id"]
            val = fixed.get(fid, f["default"])
            if f["type"] == "bool":
                wbox, _ = self._switch_control(
                    f["label"], bool(val),
                    lambda v, k=fid: self._set_fixed_value(k, bool(v)))
            else:
                lo = float(f.get("min", 0.0)); hi = float(f.get("max", 1.0)); step = float(f.get("step", 0.01))
                digits = 0 if step >= 1 else (3 if step < 0.01 else 2)
                wbox, _s, _l = self._slider_control(
                    f["label"], lo, hi, step, float(val),
                    lambda v, k=fid: self._set_fixed_value(k, float(v)), digits=digits,
                    default=float(f["default"]))
            box.append(wbox)
        return self._editor_scroll(box)

    def _set_parallax(self, value):
        self.config.setdefault("stack", {})["parallax_enabled"] = bool(value)
        self.update_shader()

    def _set_auto_depth(self, value):
        self.config["auto_depth"] = bool(value)
        ctrl = self._get_auto_depth_controller()
        if not value:
            ctrl.cancel_all()
        self.update_shader()
        if value:
            self._auto_depth_backfill()

    def _set_fixed_value(self, fid, value):
        self.config["master"].setdefault("fixed", {})[fid] = value
        self.update_shader()

    def _build_module_editor(self):
        inst = self._selected_module()
        mods = self._node_modules()
        idx = self.selected_module_idx
        mid = inst.get("type", "")
        mdef = self.manifest["modules_by_id"].get(mid)
        box = Gtk.Box(orientation=Gtk.Orientation.VERTICAL, spacing=8)
        box.set_margin_top(8); box.set_margin_bottom(8)
        box.set_margin_start(10); box.set_margin_end(10)
        if mdef is None:
            box.append(Gtk.Label(label=f"Unknown module '{mid}'", halign=Gtk.Align.START))
            return box
        title = Gtk.Label(label=f"{mdef['label']} ({mid})", halign=Gtk.Align.START)
        title.add_css_class("heading")
        box.append(title)
        if mdef.get("description"):
            desc = Gtk.Label(label=mdef["description"], halign=Gtk.Align.START, wrap=True)
            desc.add_css_class("dim-label")
            box.append(desc)
        inst.setdefault("params", {})

        def set_param(pid, value, i=idx):
            m = mods[i] if 0 <= i < len(mods) else None
            if m is None:
                return
            m.setdefault("params", {})[pid] = value
            self.update_shader()
            self._refresh_module_summary(i)

        def set_field(field, value, i=idx):
            m = mods[i] if 0 <= i < len(mods) else None
            if m is None:
                return
            m[field] = value
            self.update_shader()
            self._refresh_module_summary(i)

        current_group = None
        group_box = box
        for p in mdef["params"]:
            grp = p.get("group")
            if grp and grp != current_group:
                current_group = grp
                exp = Gtk.Expander(label=grp)
                exp.set_expanded(True)
                exp.add_css_class("heading")
                gbody = Gtk.Box(orientation=Gtk.Orientation.VERTICAL, spacing=6)
                gbody.set_margin_start(6)
                exp.set_child(gbody)
                box.append(exp)
                group_box = gbody
            elif not grp and current_group is not None:
                current_group = None
                group_box = box
            pid = p["id"]
            ptype = p["type"]
            val = inst["params"].get(pid, p["default"])
            if ptype == "float":
                lo = float(p.get("min", 0.0)); hi = float(p.get("max", 1.0)); step = float(p.get("step", 0.01))
                digits = 0 if step >= 1 else (3 if step < 0.01 else 2)
                wbox, _s, _l = self._slider_control(
                    p["label"], lo, hi, step, float(val),
                    lambda v, pid=pid: set_param(pid, float(v)), digits=digits,
                    default=float(p["default"]))
            elif ptype == "bool":
                wbox, _sw = self._switch_control(
                    p["label"], bool(val), lambda v, pid=pid: set_param(pid, bool(v)))
            elif ptype == "colour":
                wbox, _btn = self._color_control(
                    p["label"], val, lambda v, pid=pid: set_param(pid, v))
            elif ptype == "enum":
                opts = p.get("options", [])
                labels = [o["label"] for o in opts]
                values = [o["value"] for o in opts]
                sel = values.index(val) if val in values else 0
                wbox, _dd = self._dropdown_control(
                    p["label"], labels, sel,
                    lambda i, pid=pid, values=values: set_param(pid, values[i]))
            elif ptype == "int":
                wbox = Gtk.Box(orientation=Gtk.Orientation.HORIZONTAL, spacing=8)
                lbl = self._control_label(p["label"])
                spin = Gtk.SpinButton.new_with_range(float(p["min"]), float(p["max"]), float(p.get("step", 1)))
                spin.set_digits(0)
                spin.set_value(float(val))
                spin.set_hexpand(True)
                spin.connect("value-changed", lambda w, pid=pid: (not self._updating_ui) and set_param(pid, int(round(w.get_value()))))
                wbox.append(lbl); wbox.append(spin)
            else:
                continue
            group_box.append(wbox)

        box.append(Gtk.Separator())
        # Data selector
        if self.selected_node == "master":
            data_labels = ["Previous", "Canvas"]
        else:
            data_labels = ["Previous", "Original"]
        data_val = 1 if inst.get("data", "previous") == "source" else 0
        dbox, _ = self._dropdown_control(
            "Data", data_labels, data_val,
            lambda i: set_field("data", "source" if i == 1 else "previous"))
        box.append(dbox)
        abox, _s, _l = self._slider_control(
            "Amount", 0.0, 1.0, 0.01, float(inst.get("amount", 1.0)),
            lambda v: set_field("amount", float(v)), default=1.0)
        box.append(abox)
        if mdef["kind"] == "contribution":
            bbox, _ = self._dropdown_control(
                "Blend", BLEND_LABELS, int(inst.get("blend", 0)),
                lambda i: set_field("blend", int(i)))
            box.append(bbox)
        if mdef.get("usesDirection"):
            dirbox, _s, _l = self._slider_control(
                "Direction (deg)", 0.0, 360.0, 1.0, float(inst.get("direction", 0.0)),
                lambda v: set_field("direction", float(v)), digits=0, default=0.0)
            box.append(dirbox)
        box.append(Gtk.Separator())
        reset = Gtk.Button(label="Reset to Defaults")
        reset.connect("clicked", lambda b: self._reset_module(idx))
        remove = Gtk.Button(label="Remove")
        remove.add_css_class("destructive-action")
        remove.connect("clicked", lambda b: self._remove_module(idx))
        btn_row = self._action_row([reset, remove])
        box.append(btn_row)
        return self._editor_scroll(box)

    def _refresh_module_summary(self, idx):
        mods = self._node_modules()
        if not (0 <= idx < len(mods)):
            return
        summary = self._module_summary(mods[idx])
        for lbl, i in self._module_row_labels:
            if i == idx:
                lbl.set_text(summary)
                lbl.set_tooltip_text(summary)
                break

    def _reset_module(self, idx):
        mods = self._node_modules()
        if not (0 <= idx < len(mods)):
            return
        inst = mods[idx]
        mid = inst.get("type", "")
        if mid not in self.manifest["modules_by_id"]:
            return
        fresh = new_module_instance(self.manifest, mid)
        inst.clear(); inst.update(fresh)
        self._rebuild_effects_stack()
        self._rebuild_editor()
        self.update_shader()

    # ---- header / engine lifecycle / presets --------------------------------------------

    def _preset_entries(self):
        entries = []
        seen = set()
        for label, d in (("", PRESET_DIR), (" (user)", USER_PRESET_DIR)):
            if not os.path.isdir(d):
                continue
            for f in sorted(os.listdir(d)):
                if not f.endswith(".json"):
                    continue
                path = os.path.join(d, f)
                key = path
                if key in seen:
                    continue
                seen.add(key)
                entries.append((os.path.splitext(f)[0] + label, path))
        return entries

    def _refresh_presets(self):
        if not hasattr(self, "preset_dd"):
            return
        entries = self._preset_entries()
        self._preset_paths = [p for _, p in entries]
        labels = [n for n, _ in entries]
        was = self._updating_ui
        self._updating_ui = True
        try:
            if labels:
                self.preset_dd.set_model(Gtk.StringList.new(labels))
                self.preset_dd.set_selected(Gtk.INVALID_LIST_POSITION)
                self.preset_dd.set_sensitive(True)
            else:
                self.preset_dd.set_model(Gtk.StringList.new(["No presets"]))
                self.preset_dd.set_selected(0)
                self.preset_dd.set_sensitive(False)
        finally:
            self._updating_ui = was

    def _on_preset_selected(self, dropdown, pspec):
        if self._updating_ui:
            return
        idx = dropdown.get_selected()
        if idx == Gtk.INVALID_LIST_POSITION or idx < 0 or idx >= len(self._preset_paths):
            return
        path = self._preset_paths[idx]
        self.apply_preset(path)
        was = self._updating_ui
        self._updating_ui = True
        try:
            dropdown.set_selected(Gtk.INVALID_LIST_POSITION)
        finally:
            self._updating_ui = was

    def apply_preset(self, path):
        try:
            with open(path, "r") as f:
                loaded = json.load(f)
        except (json.JSONDecodeError, OSError) as e:
            print(f"Failed to load preset: {e}", file=sys.stderr)
            return
        cfg, report = migrate_config(loaded, self.manifest)
        self.config = cfg
        self.migration_report = report
        ensure_layer_ids(self.config.get("layers", []))
        if "monitor_layout" in loaded:
            for name, layout in loaded["monitor_layout"].items():
                if name in self.monitor_geometry:
                    self.monitor_geometry[name]["x"] = layout["x"]
                    self.monitor_geometry[name]["y"] = layout["y"]
            self.canvas.logic.update_bounds()
        self.selected_node = "layer"
        self.selected_layer_idx = 0
        self.selected_module_idx = -1
        if hasattr(self, "canvas"):
            self.canvas.selected_layer = 0
            self.canvas.queue_draw()
        self._rebuild_layer_list()
        self._rebuild_effects_stack()
        self._rebuild_editor()
        self._sync_engine_widgets()
        self._update_layer_order_buttons()
        self.update_shader()
        self.status_label.set_text(f"Loaded preset: {os.path.basename(path)}")

    def _ensure_user_preset_dir(self):
        try:
            os.makedirs(USER_PRESET_DIR, exist_ok=True)
        except OSError:
            pass

    def on_save_preset(self, btn):
        self._ensure_user_preset_dir()
        dialog = Gtk.FileDialog(); dialog.set_title("Save Preset"); dialog.set_initial_name("my_preset.json")
        if os.path.isdir(USER_PRESET_DIR):
            dialog.set_initial_folder(Gio.File.new_for_path(USER_PRESET_DIR))
        dialog.save(self.get_active_window(), None, self.on_preset_saved)

    def on_preset_saved(self, dialog, result):
        try:
            file = dialog.save_finish(result)
        except GLib.Error:
            return
        if not file:
            return
        ensure_layer_ids(self.config.get("layers", []))
        self.config["config_version"] = CONFIG_VERSION
        path = file.get_path()
        try:
            self._atomic_json(path, self.config, indent=4)
        except OSError as e:
            self.status_label.set_text(f"Save preset failed: {e}")
            return
        self._refresh_presets()
        self.status_label.set_text(f"Saved preset: {os.path.basename(path)}")

    def on_load_preset(self, btn):
        self._ensure_user_preset_dir()
        dialog = Gtk.FileDialog(); dialog.set_title("Load Preset")
        if os.path.isdir(USER_PRESET_DIR):
            dialog.set_initial_folder(Gio.File.new_for_path(USER_PRESET_DIR))
        dialog.open(self.get_active_window(), None, self.on_preset_loaded)

    def on_preset_loaded(self, dialog, result):
        try:
            file = dialog.open_finish(result)
            if not file:
                return
            self.apply_preset(file.get_path())
        except GLib.Error:
            pass

    def _toggle_autostart(self, active):
        os.makedirs(SYSTEMD_DIR, exist_ok=True)
        success = False
        if active:
            after_units = ["graphical-session.target"] + [
                u for u in detect_audio_service_units() if u != "graphical-session.target"]
            service_content = f"""[Unit]
Description=Asciiscape Wallpaper Engine
After={' '.join(after_units)}
PartOf=graphical-session.target
StartLimitIntervalSec=300
StartLimitBurst=10

[Service]
ExecStart={ENGINE_PATH} --spec {SPEC_PATH} --lib {LIB_PATH}
Restart=always
RestartSec=0

# Bound the residual driver-side growth, which scales with presented frames and only
# appears after the process has run for a while; a restart returns it to a clean state.
# MemoryHigh equals MemoryMax on purpose: the footprint is almost entirely anonymous, so
# reclaiming would just thrash for an hour before the hard kill that is coming anyway.
MemoryHigh=400M
MemoryMax=400M
RuntimeMaxSec=86400


NoNewPrivileges=yes
CapabilityBoundingSet=
ProtectSystem=strict
ProtectHome=read-only
PrivateTmp=yes
ProtectKernelTunables=yes
ProtectKernelModules=yes
ProtectControlGroups=yes
ProtectClock=yes
ProtectHostname=yes
RestrictSUIDSGID=yes
RestrictRealtime=yes
RestrictNamespaces=yes
RestrictAddressFamilies=AF_UNIX AF_NETLINK
LockPersonality=yes
UMask=0077

[Install]
WantedBy=default.target
"""
            try:
                with open(SERVICE_FILE, "w") as f:
                    f.write(service_content)
                subprocess.run(["systemctl", "--user", "daemon-reload"], check=True)
                subprocess.run(["systemctl", "--user", "enable", "--now", "asciiscape.service"], check=True)
                if self.process is not None:
                    self.stop_engine()
                if hasattr(self, "status_label"):
                    self.status_label.set_text("Engine moved to background autostart.")
                success = True
            except Exception as e:
                if hasattr(self, "status_label"):
                    self.status_label.set_text(f"Autostart failed: {e}")
        else:
            try:
                subprocess.run(["systemctl", "--user", "disable", "--now", "asciiscape.service"], stderr=subprocess.DEVNULL)
            except Exception:
                pass
            if os.path.exists(SERVICE_FILE):
                try:
                    os.remove(SERVICE_FILE)
                except OSError:
                    pass
            subprocess.run(["systemctl", "--user", "daemon-reload"], stderr=subprocess.DEVNULL)
            success = True
        if success and hasattr(self, "start_btn"):
            if active:
                self.start_btn.set_label("Reload")
                self.start_btn.set_sensitive(True)
                self.stop_btn.set_sensitive(False)
            else:
                self.start_btn.set_label("Start")
                self.start_btn.set_sensitive(True)
                self.stop_btn.set_sensitive(False)

    def _service_exec_path(self):
        try:
            with open(SERVICE_FILE, "r") as f:
                for line in f:
                    line = line.strip()
                    if line.startswith("ExecStart="):
                        return line.split("=", 1)[1].split()[0]
        except OSError:
            pass
        return ENGINE_PATH

    def _read_btime(self):
        try:
            for line in open("/proc/stat"):
                if line.startswith("btime "):
                    return float(line.split()[1])
        except OSError:
            pass
        return None

    def _check_stale_daemon(self):
        try:
            active = subprocess.check_output(
                ["systemctl", "--user", "is-active", "asciiscape.service"],
                stderr=subprocess.DEVNULL).decode().strip()
            if active != "active":
                return False
            pid_s = subprocess.check_output(
                ["systemctl", "--user", "show", "-p", "MainPID", "--value", "asciiscape.service"],
                stderr=subprocess.DEVNULL).decode().strip()
            if not pid_s or pid_s == "0":
                return False
            with open(f"/proc/{pid_s}/stat") as f:
                stat = f.read()
            epoch = parse_proc_start_epoch(stat, self._read_btime() or 0.0, os.sysconf("SC_CLK_TCK"))
            bin_path = self._service_exec_path()
            mtime = os.path.getmtime(bin_path) if os.path.exists(bin_path) else None
            if service_binary_is_stale(active, mtime, epoch):
                subprocess.run(["systemctl", "--user", "restart", "asciiscape.service"], check=True)
                if hasattr(self, "status_label"):
                    self.status_label.set_text("Engine updated — restarted background service.")
                return True
        except Exception:
            pass
        return False

    def on_start(self, btn):
        if self.config.get("autostart_enabled"):
            try:
                subprocess.run(["systemctl", "--user", "restart", "asciiscape.service"], check=True)
                self.status_label.set_text("Engine restarted via systemd.")
            except Exception as e:
                self.status_label.set_text(f"Restart failed: {e}")
            return
        self.stop_engine()
        if self._shader_timer_id:
            GLib.source_remove(self._shader_timer_id); self._shader_timer_id = 0
        self._write_engine_json()
        self._flush_shader()
        if not os.path.exists(ENGINE_PATH):
            self.status_label.set_text(f"Engine not found: {ENGINE_PATH}"); return
        if not os.path.exists(SPEC_PATH):
            self.status_label.set_text(f"Spec not found: {SPEC_PATH}"); return
        cmd = [ENGINE_PATH, "--spec", SPEC_PATH, "--lib", LIB_PATH]
        try:
            self.stderr_file = tempfile.NamedTemporaryFile(mode='w+b', prefix='asciiscape-engine-', suffix='.log', delete=False)
            self.process = subprocess.Popen(cmd, stdout=subprocess.DEVNULL, stderr=self.stderr_file,
                                            stdin=subprocess.PIPE, text=True, bufsize=1)
        except OSError as e:
            self.status_label.set_text(f"Launch failed: {e}"); self.process = None; return
        self.paused_monitors.clear()
        self._fullscreen_timer_id = 0
        self._sync_fullscreen_timer()
        self.status_label.set_text("Running...")
        self.start_btn.set_sensitive(False); self.stop_btn.set_sensitive(True)
        GLib.timeout_add(500, self._check_process)

    def _pause_target_ready(self):
        """True when pause commands can reach an engine: either the engine
        launched from this GUI (stdin pipe) or the background service daemon
        (daemon-served preview socket)."""
        if self.process is not None and self.process.poll() is None:
            return True
        pm = self.preview_manager
        return bool(pm is not None and getattr(pm, "connected", False))

    def _send_pause(self):
        names = sorted(self.paused_monitors)
        sent = False
        if self.process and self.process.stdin:
            try:
                self.process.stdin.write("pause " + " ".join(names) + "\n")
                self.process.stdin.flush()
                sent = True
            except Exception:
                pass
        if not sent and self.preview_manager is not None:
            try:
                sent = bool(self.preview_manager.send_pause(names))
            except Exception:
                sent = False
        return sent

    def _fullscreen_poll_enabled(self):
        # Always-on per-monitor fullscreen pause: poll whenever hyprctl is
        # available and a pause target exists. No user toggle.
        return should_poll_fullscreen(self._hyprctl_ok, self._pause_target_ready())

    def _sync_fullscreen_timer(self):
        enabled = self._fullscreen_poll_enabled()
        ready = self._pause_target_ready()
        if not enabled or not ready:
            if self._fullscreen_timer_id:
                GLib.source_remove(self._fullscreen_timer_id)
                self._fullscreen_timer_id = 0
            if self.paused_monitors:
                self.paused_monitors.clear()
                # If hyprctl disappeared while a fullscreen monitor was paused,
                # resume it; if the engine simply went away there is nobody to tell.
                if ready:
                    self._send_pause()
            return
        if not self._fullscreen_timer_id:
            self._fullscreen_timer_id = GLib.timeout_add(1000, self._check_fullscreen)

    def _check_fullscreen(self):
        if not self._fullscreen_poll_enabled():
            self._fullscreen_timer_id = 0
            if self.paused_monitors:
                self.paused_monitors.clear()
                self._send_pause()
            return False
        if not self._pause_target_ready():
            self._fullscreen_timer_id = 0
            self.paused_monitors.clear()
            return False
        try:
            mout = subprocess.check_output(["hyprctl", "monitors", "-j"], stderr=subprocess.DEVNULL,
                                           text=True, timeout=2)
            monks = json.loads(mout)
            cout = subprocess.check_output(["hyprctl", "clients", "-j"], stderr=subprocess.DEVNULL,
                                           text=True, timeout=2)
            clients = json.loads(cout)
        except Exception:
            return True
        paused_names = fullscreen_monitor_names(monks, clients, self.monitor_geometry.keys())
        if paused_names != self.paused_monitors:
            self.paused_monitors = paused_names
            self._send_pause()
        return True

    def _check_process(self):
        if self.process is None:
            return False
        code = self.process.poll()
        if code is None:
            return True
        err = ""
        if self.stderr_file is not None:
            try:
                self.stderr_file.flush()
                with open(self.stderr_file.name, "rb") as f:
                    err = f.read().decode(errors="replace").strip()
            except OSError:
                pass
            try:
                os.unlink(self.stderr_file.name); self.stderr_file.close()
            except OSError:
                pass
            self.stderr_file = None
        if code != 0:
            log_path = os.path.expanduser("~/.cache/asciiscape-engine.log")
            try:
                os.makedirs(os.path.dirname(log_path), exist_ok=True)
                with open(log_path, "w") as f:
                    f.write(err or "(no stderr from engine)\n")
            except OSError:
                pass
            self.status_label.set_text(f"Engine failed (code {code}) — see {log_path}")
            self._show_error(err)
        else:
            self.status_label.set_text("Engine exited normally.")
        self.start_btn.set_sensitive(True); self.stop_btn.set_sensitive(False)
        self.process = None
        return False

    def _show_error(self, detail):
        dialog = Gtk.Window(transient_for=self.get_active_window(), modal=True, title="Engine failed")
        dialog.set_default_size(700, 400)
        box = Gtk.Box(orientation=Gtk.Orientation.VERTICAL, spacing=8)
        box.set_margin_top(10); box.set_margin_bottom(10); box.set_margin_start(10); box.set_margin_end(10)
        view = Gtk.TextView(); view.set_editable(False); view.set_monospace(True)
        view.get_buffer().set_text(detail or "(no output)")
        scroll = Gtk.ScrolledWindow(); scroll.set_vexpand(True); scroll.set_child(view)
        box.append(scroll)
        close = Gtk.Button(label="Close"); close.connect("clicked", lambda b: dialog.destroy())
        box.append(close); dialog.set_child(box); dialog.present()

    def on_stop(self, btn):
        if self.config.get("autostart_enabled"):
            self.status_label.set_text("Autostart is active. Turn off the Autostart switch to stop.")
            return
        self.stop_engine()
        self.status_label.set_text("Stopped.")
        self.start_btn.set_sensitive(True); self.stop_btn.set_sensitive(False)

    def stop_engine(self):
        if self._fullscreen_timer_id:
            GLib.source_remove(self._fullscreen_timer_id)
            self._fullscreen_timer_id = 0
        if self.paused_monitors:
            self.paused_monitors.clear()
            self._send_pause()
        if self.process is not None:
            if self.process.stdin:
                try:
                    self.process.stdin.close()
                except Exception:
                    pass
            self.process.terminate()
            try:
                self.process.wait(timeout=2)
            except subprocess.TimeoutExpired:
                self.process.kill()
                try:
                    self.process.wait(timeout=2)
                except subprocess.TimeoutExpired:
                    pass
            self.process = None
        if self.stderr_file is not None:
            try:
                os.unlink(self.stderr_file.name)
            except OSError:
                pass
            try:
                self.stderr_file.close()
            except Exception:
                pass
            self.stderr_file = None

    def _on_window_close(self, win):
        self.stop_engine()
        if self._preview_visibility_timer_id:
            GLib.source_remove(self._preview_visibility_timer_id)
            self._preview_visibility_timer_id = 0
        if self._layout_timer_id:
            GLib.source_remove(self._layout_timer_id)
            self._layout_timer_id = 0
        if self.preview_manager:
            self.preview_manager.set_bypass(False)
            self.preview_manager.stop()
        self._preview_active = False
        self.win = None
        return False

    # ---- auto depth ---------------------------------------------------------------------

    def _ensure_depth_worker(self):
        if self._depth_queue is None:
            self._depth_queue = queue.Queue()
            self._depth_worker_thread = threading.Thread(target=self._depth_worker, daemon=True)
            self._depth_worker_thread.start()

    def _depth_worker(self):
        while True:
            job, done = self._depth_queue.get()
            try:
                res = job()
                err = None
            except Exception as e:
                res, err = None, str(e)
            GLib.idle_add(done, res, err)

    def _depth_submit(self, fn, done):
        self._ensure_depth_worker()
        self._depth_queue.put((fn, done))

    def _depth_schedule(self, delay_ms, fn):
        def _fire():
            fn()
            return False
        return GLib.timeout_add(int(delay_ms), _fire)

    def _depth_cancel(self, token):
        try:
            GLib.source_remove(token)
        except Exception:
            pass

    def _layer_image_for_id(self, lid):
        layer = self._layer_by_id(lid)
        return layer.get("image", "") if layer is not None else None

    def _auto_depth_status(self, text, error=False):
        try:
            self.status_label.set_text(text)
        except Exception:
            pass

    def _apply_auto_depth(self, lid, path):
        if not self._update_layer_by_id(lid, {"depth_image": path}):
            return False
        idx = self._layer_index_by_id(lid)
        if self.selected_node == "layer" and idx == self.selected_layer_idx:
            lbl = self._editor_labels.get("depth")
            if lbl is not None:
                lbl.set_text(os.path.basename(path))
                lbl.set_tooltip_text(path)
        self._refresh_layer_summaries()
        self.update_shader()
        if getattr(self, "canvas", None) is not None:
            self.canvas.queue_draw()
        return True

    def _get_auto_depth_controller(self):
        if self.auto_depth_controller is None:
            self.auto_depth_controller = AutoDepthController(
                apply_depth=self._apply_auto_depth,
                status=self._auto_depth_status,
                schedule=self._depth_schedule,
                cancel_schedule=self._depth_cancel,
                submit=self._depth_submit,
                current_image=self._layer_image_for_id)
        return self.auto_depth_controller

    def _request_auto_depth(self, lid, manual=False):
        layer = self._layer_by_id(lid)
        if layer is None or not layer.get("image"):
            return None
        auto_on = bool(self.config.get("auto_depth", True))
        ctrl = self._get_auto_depth_controller()
        if not manual and (not auto_on or not needs_depth(layer, ctrl.cache_dir)):
            return None
        return ctrl.request(
            lid, layer.get("image", ""), auto_enabled=auto_on, manual=manual)

    def _auto_depth_backfill(self):
        auto_on = bool(self.config.get("auto_depth", True))
        ctrl = self._get_auto_depth_controller()
        for lid, image_path in backfill_targets(self.config.get("layers", []), auto_on,
                                               ctrl.cache_dir):
            if self._layer_by_id(lid) is not None:
                ctrl.request(lid, image_path, auto_enabled=True)

    # ---- image / depth callbacks --------------------------------------------------------

    def on_select_layer_image(self, btn, layer_id):
        dialog = Gtk.FileDialog()
        dialog.open(self.get_active_window(), None, self.on_layer_image_chosen, layer_id)

    def on_layer_image_chosen(self, dialog, result, layer_id):
        try:
            file = dialog.open_finish(result)
            if not file:
                return
            path = file.get_path()
            idx = self._layer_index_by_id(layer_id)
            if idx < 0:
                return
            layer = self.config["layers"][idx]
            self._get_auto_depth_controller().cancel(layer_id)
            if set_layer_image(layer, path):
                dlbl = self._editor_labels.get("depth")
                if dlbl is not None:
                    dlbl.set_text("No depth")
                    dlbl.set_tooltip_text(None)
            lbl = self._editor_labels.get("image")
            if lbl is not None:
                lbl.set_text(os.path.basename(path))
                lbl.set_tooltip_text(path)
            g_min_x = min(m["x"] for m in self.monitor_geometry.values())
            g_min_y = min(m["y"] for m in self.monitor_geometry.values())
            g_max_x = max(m["x"] + m["w"] for m in self.monitor_geometry.values())
            g_max_y = max(m["y"] + m["h"] for m in self.monitor_geometry.values())
            cw = max(1.0, g_max_x - g_min_x); ch = max(1.0, g_max_y - g_min_y)
            cx = g_min_x + cw / 2; cy = g_min_y + ch / 2
            try:
                info = GdkPixbuf.Pixbuf.get_file_info(path)
                img_w, img_h = info[1], info[2]
                if img_w == 0 or img_h == 0:
                    raise ValueError("Invalid image size")
                scale = min(1.0, (cw * 0.5) / img_w, (ch * 0.5) / img_h)
                lw = max(50, int(img_w * scale)); lh = max(50, int(img_h * scale))
            except Exception:
                lw, lh = 1920, 1080
            layer.update({"x": int(cx - lw / 2), "y": int(cy - lh / 2), "w": lw, "h": lh})
            self._refresh_layer_summaries()
            self.update_shader()
            self.canvas.queue_draw()
            self.select_node("layer", idx)
            self._request_auto_depth(layer_id)
        except GLib.Error:
            pass

    def on_select_layer_depth(self, btn, layer_id, label=None):
        dialog = Gtk.FileDialog()
        dialog.open(self.get_active_window(), None, self.on_layer_depth_chosen, layer_id)

    def on_layer_depth_chosen(self, dialog, result, layer_id):
        try:
            file = dialog.open_finish(result)
            if not file:
                return
            path = file.get_path()
            self._get_auto_depth_controller().cancel(layer_id)
            if not self._update_layer_by_id(layer_id, {"depth_image": path}):
                return
            lbl = self._editor_labels.get("depth")
            if lbl is not None:
                lbl.set_text(os.path.basename(path))
                lbl.set_tooltip_text(path)
            self.update_shader()
            self.canvas.queue_draw()
        except GLib.Error:
            pass

    def on_export_layer_depth(self, btn, layer_id):
        idx = self._layer_index_by_id(layer_id)
        if idx < 0:
            return
        img_path = self.config["layers"][idx].get("image", "")
        if not img_path:
            self.status_label.set_text("Select an image for this layer first.")
            return
        try:
            from PIL import Image
            img = Image.open(img_path)
            w, h = img.size
            dep_path = self.config["layers"][idx].get("depth_image", "")
            if dep_path and os.path.exists(dep_path):
                dep_img = Image.open(dep_path).convert("L").resize((w, h), Image.BILINEAR)
            else:
                dep_img = Image.new("L", (w, h), 0)
            base_name = os.path.splitext(os.path.basename(img_path))[0]
            out_path = os.path.expanduser(f"~/Pictures/{base_name}_depth_template.png")
            dep_img.save(out_path, "PNG")
            self.status_label.set_text(f"Exported to {out_path}")
        except Exception as e:
            self.status_label.set_text(f"Export failed: {e}")

    def on_generate_depth(self, btn, layer_id):
        idx = self._layer_index_by_id(layer_id)
        if idx < 0:
            return
        image_path = self.config["layers"][idx].get("image", "")
        if not image_path:
            self.status_label.set_text("Select an image for this layer first.")
            return
        btn.set_sensitive(False)
        self.status_label.set_text("Generating depth map...")

        def worker():
            try:
                script = os.path.join(SCRIPT_DIR, "depth_ai.py")
                result = subprocess.run([sys.executable, script, image_path],
                                        capture_output=True, text=True, check=True)
                lines = [ln for ln in result.stdout.strip().splitlines() if ln.strip()]
                if not lines:
                    raise RuntimeError("depth_ai.py produced no output")
                GLib.idle_add(done, lines[-1])
            except subprocess.CalledProcessError as e:
                err = (e.stderr or "").strip().splitlines()
                GLib.idle_add(fail, err[-1] if err else f"exit {e.returncode}")
            except Exception as e:
                GLib.idle_add(fail, str(e))

        def done(depth_path):
            cur = self._layer_by_id(layer_id)
            if cur is None or cur.get("image", "") != image_path:
                return
            btn.set_sensitive(True)
            if self._update_layer_by_id(layer_id, {"depth_image": depth_path}):
                lbl = self._editor_labels.get("depth")
                if lbl is not None:
                    lbl.set_text(os.path.basename(depth_path))
                    lbl.set_tooltip_text(depth_path)
            try:
                btn.set_sensitive(True)
            except Exception:
                pass
            self.update_shader()
            self.canvas.queue_draw()
            self.status_label.set_text("Depth map generated.")
            return False

        def fail(msg):
            try:
                btn.set_sensitive(True)
            except Exception:
                pass
            actionable = onnx_missing_message(msg)
            self.status_label.set_text(actionable or f"AI failed: {msg}")
            return False

        threading.Thread(target=worker, daemon=True).start()

    # ---- canvas chrome ------------------------------------------------------------------

    def _set_bypass(self, active):
        self._bypass = bool(active)
        if self.preview_manager is not None:
            self.preview_manager.set_bypass(self._bypass)

    def _on_bypass_pressed(self, gesture, n_press, x, y):
        self._set_bypass(True)

    def _on_bypass_released(self, gesture, n_press, x, y):
        self._set_bypass(False)

    def _on_bypass_cancel(self, gesture, sequence):
        self._set_bypass(False)

    def on_export_canvas(self, btn):
        g_min_x = min(m["x"] for m in self.monitor_geometry.values())
        g_min_y = min(m["y"] for m in self.monitor_geometry.values())
        g_max_x = max(m["x"] + m["w"] for m in self.monitor_geometry.values())
        g_max_y = max(m["y"] + m["h"] for m in self.monitor_geometry.values())
        max_w = max(16, int((g_max_x - g_min_x) * 8))
        max_h = max(16, int((g_max_y - g_min_y) * 8))
        out_path = os.path.expanduser("~/Pictures/asciiscape_canvas_template.png")
        try:
            if self._shader_timer_id:
                GLib.source_remove(self._shader_timer_id); self._shader_timer_id = 0
            self._flush_shader()
            cmd = [
                ENGINE_PATH, "--snapshot", out_path, "--spec", SPEC_PATH,
                "--lib", LIB_PATH, "--size", f"{max_w}x{max_h}",
                "--global-min", f"{int(g_min_x)},{int(g_min_y)}",
                "--global-max", f"{int(g_max_x)},{int(g_max_y)}",
                "--seconds", "0.1", "--export-base",
            ]
            subprocess.run(cmd, check=True)
            self.status_label.set_text(f"Saved canvas template to {out_path}")
        except Exception as e:
            self.status_label.set_text(f"Failed to export: {e}")

    # ---- preview ------------------------------------------------------------------------

    def _preview_bounds(self):
        logic = self.canvas.logic
        return {
            "min_x": logic.min_x, "min_y": logic.min_y,
            "max_x": logic.min_x + logic.width,
            "max_y": logic.min_y + logic.height,
        }

    def _compute_preview_active(self):
        if self.win is None:
            return False
        if not self.win.get_visible() or not self.win.get_mapped():
            return False
        try:
            surface = self.win.get_surface()
            if surface is not None and hasattr(surface, "get_state"):
                state = surface.get_state()
                if state & Gdk.ToplevelState.MINIMIZED:
                    return False
        except Exception:
            pass
        return True

    def _update_preview_active(self):
        active = self._compute_preview_active()
        self._preview_active = active
        if self.preview_manager is not None:
            self.preview_manager.set_active(active)

    def _poll_preview_visibility(self):
        if self.win is None:
            self._preview_visibility_timer_id = 0
            return False
        self._update_preview_active()
        return True

    def on_preview_state(self, connected):
        # The background daemon receives pause commands over the preview
        # socket, so start/stop fullscreen polling when that link comes and goes.
        if hasattr(self, "_sync_fullscreen_timer"):
            self._sync_fullscreen_timer()
        if self.win is None or self.canvas is None:
            return
        if connected:
            pass
        else:
            self.canvas.clear_frame()
            self.canvas.set_hint("Start the service for live preview")

    def on_preview_frame(self, w, h, data):
        if w <= 0 or h <= 0:
            return
        try:
            texture = Gdk.MemoryTexture.new(w, h, Gdk.MemoryFormat.R8G8B8A8,
                                            GLib.Bytes.new(data), w * 4)
            if getattr(self.canvas, "hint", None):
                self.canvas.set_hint(None)
            self.canvas.set_frame(texture)
        except Exception as e:
            print(f"Preview frame rejected: {e}", file=sys.stderr)

    # ---- main window --------------------------------------------------------------------

    def on_copy_diagnostics(self, btn):
        if hasattr(self, "diag_status"):
            self.diag_status.set_text("Collecting diagnostics…")
        btn.set_sensitive(False)
        GLib.idle_add(self._copy_diagnostics_work, btn)

    def _copy_diagnostics_work(self, btn):
        try:
            r = subprocess.run([sys.executable, DOCTOR_PATH], capture_output=True, text=True, timeout=30)
            text = r.stdout or ""
            if not text.strip() and r.returncode != 0:
                raise RuntimeError((r.stderr.strip() or f"doctor exited {r.returncode}")[:200])
            if r.stderr.strip():
                text += ("\n" if text else "") + r.stderr
            if not text.strip():
                text = f"Doctor produced no output (rc {r.returncode})"
            ok, detail = copy_to_clipboard(text, gdk_set=_gdk_set_clipboard)
            if not ok:
                raise RuntimeError(detail)
            if hasattr(self, "diag_status"):
                self.diag_status.set_text("Diagnostics copied to clipboard")
        except Exception as e:
            if hasattr(self, "diag_status"):
                self.diag_status.set_text(f"Copy diagnostics failed: {e}")
        finally:
            btn.set_sensitive(True)
        return False

    def _build_engine_tab(self):
        eng_scroll = Gtk.ScrolledWindow()
        eng_scroll.set_policy(Gtk.PolicyType.NEVER, Gtk.PolicyType.AUTOMATIC)
        eng_scroll.set_vexpand(True)
        eng_box = Gtk.Box(orientation=Gtk.Orientation.VERTICAL, spacing=8)
        eng_box.set_margin_top(10); eng_box.set_margin_bottom(10)
        eng_box.set_margin_start(10); eng_box.set_margin_end(10)
        eng_box.set_valign(Gtk.Align.START)
        eng_box.append(self._editor_section("Engine Runtime"))
        diag_row = Gtk.Box(orientation=Gtk.Orientation.HORIZONTAL, spacing=8)
        copy_btn = Gtk.Button(label="Copy Diagnostics")
        copy_btn.set_tooltip_text("Run asciiscape-doctor and copy the report to the clipboard")
        copy_btn.connect("clicked", self.on_copy_diagnostics)
        self.copy_diag_btn = copy_btn
        self.diag_status = Gtk.Label(label="", halign=Gtk.Align.START, hexpand=True, ellipsize=Pango.EllipsizeMode.END)
        self.diag_status.add_css_class("dim-label")
        diag_row.append(copy_btn); diag_row.append(self.diag_status)
        eng_box.append(diag_row)
        eng_box.append(self._cfg_slider("fps", "FPS (active)", 1.0, 144.0, 1.0))
        eng_box.append(self._cfg_slider("idle_fps", "FPS (idle)", 1.0, 60.0, 1.0))
        eng_box.append(self._cfg_slider("quality", "Quality", 0.5, 2.0, 0.1))
        eng_box.append(self._cfg_slider("pointer", "Pointer Strength", 0.0, 2.0, 0.05))
        eng_box.append(self._cfg_slider("speed", "Time Speed", 0.1, 2.0, 0.05))
        eng_box.append(self._cfg_switch("clicks", "Click Effects"))
        eng_box.append(Gtk.Separator())
        eng_box.append(self._editor_section("Font Settings"))
        eng_box.append(self._cfg_entry("charset", "Charset"))
        eng_box.append(self._cfg_entry("font", "Font Family"))
        eng_box.append(Gtk.Separator())
        eng_box.append(self._cfg_slider("cell", "Cell Size", 2.0, 32.0, 0.5))
        eng_box.append(self._cfg_slider("aspect", "Aspect Ratio", 0.1, 3.0, 0.05))
        eng_box.append(self._cfg_slider("max_cells", "Max Cells", 1000.0, 200000.0, 1000.0))
        eng_box.append(self._cfg_slider("weight", "Font Weight", 0.0, 900.0, 100.0))
        eng_box.append(Gtk.Separator())
        eng_box.append(self._cfg_slider("fill", "Glyph Fill", 0.0, 1.0, 0.01))
        eng_box.append(self._cfg_color("background", "Background"))
        eng_box.append(Gtk.Separator())
        eng_box.append(self._cfg_dropdown("shape", "Glyph Shape", SHAPE_NAMES))
        eng_box.append(self._cfg_dropdown("dither", "Dithering", DITHER_NAMES))
        eng_box.append(Gtk.Separator())
        eng_box.append(self._cfg_entry("palette", "Custom Palette"))
        eng_scroll.set_child(eng_box)
        return eng_scroll

    def _build_ui(self):
        win = Gtk.ApplicationWindow(application=self, title="Asciiscape")
        win.set_default_size(1280, 800)
        win.set_size_request(MIN_WIN_WIDTH, MIN_WIN_HEIGHT)
        win.connect("close-request", self._on_window_close)
        win.connect("map", lambda *a: self._update_preview_active())
        win.connect("unmap", lambda *a: self._update_preview_active())
        win.connect("notify::visible", lambda *a: self._update_preview_active())
        self.win = win

        main_box = Gtk.Box(orientation=Gtk.Orientation.VERTICAL, spacing=8)
        main_box.set_margin_top(10); main_box.set_margin_bottom(10)
        main_box.set_margin_start(10); main_box.set_margin_end(10)

        # Top bar
        header = Gtk.Box(orientation=Gtk.Orientation.HORIZONTAL, spacing=8)
        self.start_btn = Gtk.Button(label="Start"); self.start_btn.add_css_class("suggested-action")
        self.start_btn.connect("clicked", self.on_start)
        self.stop_btn = Gtk.Button(label="Stop"); self.stop_btn.add_css_class("destructive-action")
        self.stop_btn.connect("clicked", self.on_stop); self.stop_btn.set_sensitive(False)
        load_btn = Gtk.Button(label="Load"); load_btn.connect("clicked", self.on_load_preset)
        save_btn = Gtk.Button(label="Save"); save_btn.connect("clicked", self.on_save_preset)
        os.makedirs(USER_PRESET_DIR, exist_ok=True)
        self.preset_dd = Gtk.DropDown.new_from_strings([])
        self.preset_dd.connect("notify::selected", self._on_preset_selected)
        self._refresh_presets()
        autostart_box = Gtk.Box(spacing=5)
        autostart_lbl = Gtk.Label(label="Autostart")
        self.autostart_sw = Gtk.Switch()
        self.autostart_sw.set_active(bool(self.config.get("autostart_enabled", False)))
        self.autostart_sw.set_valign(Gtk.Align.CENTER)
        self.autostart_sw.connect("notify::active", self._on_autostart_toggle)
        autostart_box.append(autostart_lbl); autostart_box.append(self.autostart_sw)
        self.status_label = Gtk.Label(label="Ready", hexpand=True)
        header.append(self.start_btn); header.append(self.stop_btn)
        header.append(Gtk.Separator(orientation=Gtk.Orientation.VERTICAL))
        header.append(self.preset_dd); header.append(load_btn); header.append(save_btn)
        header.append(Gtk.Separator(orientation=Gtk.Orientation.VERTICAL))
        header.append(autostart_box); header.append(self.status_label)
        main_box.append(header)
        main_box.append(Gtk.Separator())

        tabs = Gtk.Stack(); tabs.set_transition_type(Gtk.StackTransitionType.SLIDE_LEFT_RIGHT)
        self.tabs = tabs
        switcher = Gtk.StackSwitcher(); switcher.set_stack(tabs)
        main_box.append(switcher); main_box.append(tabs)

        # Setup workspace
        setup_paned = Gtk.Paned(orientation=Gtk.Orientation.HORIZONTAL)
        setup_paned.set_position(720)
        setup_paned.set_vexpand(True)
        setup_paned.set_resize_start_child(True)
        setup_paned.set_resize_end_child(False)
        setup_paned.set_shrink_start_child(True)
        setup_paned.set_shrink_end_child(True)
        setup_paned.connect("notify::position", lambda *a: self._clamp_paned_layout())
        self.setup_paned = setup_paned

        # Left: canvas + chrome
        left_box = Gtk.Box(orientation=Gtk.Orientation.VERTICAL, spacing=6)
        chrome = Gtk.FlowBox()
        chrome.set_selection_mode(Gtk.SelectionMode.NONE)
        chrome.set_column_spacing(6)
        chrome.set_row_spacing(6)
        chrome.set_max_children_per_line(4)
        chrome.set_homogeneous(False)
        chrome.set_halign(Gtk.Align.START)
        self.lock_mon_btn = Gtk.ToggleButton(label="Lock Monitors")
        self.lock_mon_btn.set_active(bool(self.config.get("lock_monitors", False)))
        self.lock_mon_btn.connect("toggled", lambda b: self._on_lock_toggle("lock_monitors", b.get_active()))
        self.lock_lay_btn = Gtk.ToggleButton(label="Lock Layers")
        self.lock_lay_btn.set_active(bool(self.config.get("lock_layers", False)))
        self.lock_lay_btn.connect("toggled", lambda b: self._on_lock_toggle("lock_layers", b.get_active()))
        self.bypass_btn = Gtk.Button(label="Hold to Compare")
        self.bypass_btn.set_tooltip_text("Hold to show the plain composite scan")
        by_gest = Gtk.GestureClick()
        by_gest.set_button(1)
        by_gest.set_propagation_phase(Gtk.PropagationPhase.CAPTURE)
        by_gest.connect("pressed", self._on_bypass_pressed)
        by_gest.connect("released", self._on_bypass_released)
        by_gest.connect("cancel", self._on_bypass_cancel)
        self.bypass_btn.add_controller(by_gest)
        export_btn = Gtk.Button(label="Export Canvas Template")
        export_btn.connect("clicked", self.on_export_canvas)
        chrome.append(self.lock_mon_btn); chrome.append(self.lock_lay_btn)
        chrome.append(self.bypass_btn); chrome.append(export_btn)
        left_box.append(chrome)
        self.canvas = CanvasWidget(self, self.on_canvas_layer_selected)
        left_box.append(self.canvas)
        setup_paned.set_start_child(left_box)

        # Right column: three panes (layer stack, effects stack, effects editor)
        layer_pane = Gtk.Box(orientation=Gtk.Orientation.VERTICAL, spacing=4)
        layer_pane.set_margin_top(6); layer_pane.set_margin_bottom(6)
        layer_pane.set_margin_start(6); layer_pane.set_margin_end(6)
        lp_head = Gtk.Box(orientation=Gtk.Orientation.HORIZONTAL, spacing=6)
        lp_title = Gtk.Label(label="Layer Stack", halign=Gtk.Align.START, hexpand=True)
        lp_title.add_css_class("heading")
        self.layer_up_btn = Gtk.Button(label="▲ Up"); self.layer_up_btn.connect("clicked", self.on_move_layer_up)
        self.layer_down_btn = Gtk.Button(label="▼ Down"); self.layer_down_btn.connect("clicked", self.on_move_layer_down)
        lp_head.append(lp_title); lp_head.append(self.layer_up_btn); lp_head.append(self.layer_down_btn)
        layer_pane.append(lp_head)
        self.layer_list_scroll = Gtk.ScrolledWindow()
        self.layer_list_scroll.set_policy(Gtk.PolicyType.NEVER, Gtk.PolicyType.AUTOMATIC)
        self.layer_list_scroll.set_overlay_scrolling(False)
        self.layer_list_scroll.set_vexpand(True)
        self.layer_list_holder = Gtk.Box(orientation=Gtk.Orientation.VERTICAL)
        self.layer_list_scroll.set_child(self.layer_list_holder)
        layer_pane.append(self.layer_list_scroll)
        self._rebuild_layer_list()

        fx_pane = Gtk.Box(orientation=Gtk.Orientation.VERTICAL, spacing=4)
        fx_pane.set_margin_top(6); fx_pane.set_margin_bottom(6)
        fx_pane.set_margin_start(6); fx_pane.set_margin_end(6)
        fx_head = Gtk.Box(orientation=Gtk.Orientation.HORIZONTAL, spacing=6)
        fx_title = Gtk.Label(label="Effects Stack", halign=Gtk.Align.START, hexpand=True)
        fx_title.add_css_class("heading")
        self.add_fx_btn = Gtk.MenuButton(label="+ Add effect")
        self._add_popover = self._make_add_popover()
        self.add_fx_btn.set_popover(self._add_popover)
        fx_head.append(fx_title); fx_head.append(self.add_fx_btn)
        fx_pane.append(fx_head)
        fx_scroll = Gtk.ScrolledWindow()
        fx_scroll.set_policy(Gtk.PolicyType.NEVER, Gtk.PolicyType.AUTOMATIC)
        fx_scroll.set_overlay_scrolling(False)
        fx_scroll.set_vexpand(True)
        self._effects_holder = Gtk.Box(orientation=Gtk.Orientation.VERTICAL, spacing=2)
        fx_scroll.set_child(self._effects_holder)
        fx_pane.append(fx_scroll)

        editor_pane = Gtk.Box(orientation=Gtk.Orientation.VERTICAL, spacing=4)
        editor_pane.set_margin_top(6); editor_pane.set_margin_bottom(6)
        editor_pane.set_margin_start(6); editor_pane.set_margin_end(6)
        ed_title = Gtk.Label(label="Effects Editor", halign=Gtk.Align.START)
        ed_title.add_css_class("heading")
        editor_pane.append(ed_title)
        self._editor_holder = Gtk.Box(orientation=Gtk.Orientation.VERTICAL)
        self._editor_holder.set_vexpand(True)
        editor_pane.append(self._editor_holder)

        # Keep each right-column pane at a usable minimum height; the paned
        # positions are clamped to these bounds on every resize and drag.
        layer_pane.set_size_request(-1, LAYER_PANE_MIN_HEIGHT)
        fx_pane.set_size_request(-1, FX_PANE_MIN_HEIGHT)
        editor_pane.set_size_request(-1, EDITOR_PANE_MIN_HEIGHT)

        # Gtk.Paned holds two children; put layer stack + effects stack in an
        # inner vertical paned as the first child and the editor as the second.
        upper_paned = Gtk.Paned(orientation=Gtk.Orientation.VERTICAL)
        upper_paned.set_start_child(layer_pane)
        upper_paned.set_end_child(fx_pane)
        upper_paned.set_position(180)
        upper_paned.set_resize_start_child(True)
        upper_paned.set_resize_end_child(False)
        upper_paned.connect("notify::position", lambda *a: self._clamp_paned_layout())
        outer_paned = Gtk.Paned(orientation=Gtk.Orientation.VERTICAL)
        outer_paned.set_start_child(upper_paned)
        outer_paned.set_end_child(editor_pane)
        outer_paned.set_vexpand(True)
        outer_paned.set_position(360)
        outer_paned.set_resize_start_child(True)
        outer_paned.set_resize_end_child(False)
        outer_paned.connect("notify::position", lambda *a: self._clamp_paned_layout())
        setup_paned.set_end_child(outer_paned)
        self.upper_paned = upper_paned
        self.outer_paned = outer_paned

        tabs.add_titled(setup_paned, "setup", "Setup")
        tabs.add_titled(self._build_engine_tab(), "engine", "Engine")

        win.set_child(main_box)
        self.canvas.selected_layer = self.selected_layer_idx if self.selected_node == "layer" else -1
        self._rebuild_effects_stack()
        self._rebuild_editor()
        self._sync_layer_list_selection()
        self._update_layer_order_buttons()
        win.present()
        GLib.idle_add(self._clamp_paned_layout)
        if not self._layout_timer_id:
            self._layout_timer_id = GLib.timeout_add(200, self._layout_tick)

    def _layout_tick(self):
        self._clamp_paned_layout()
        return True

    def _clamp_paned_layout(self):
        """Keep the setup paned bounds valid as the window is resized or dragged."""
        if self._clamping_paneds:
            return False
        self._clamping_paneds = True
        try:
            sp = self.setup_paned
            if sp is not None:
                w = sp.get_width()
                if w > 1:
                    if not self._setup_sized:
                        self._setup_sized = True
                        pos = w - PANED_HANDLE - sidebar_width_for(w)
                    else:
                        pos = sp.get_position()
                    pos = clamp_sidebar_position(pos, w)
                    if pos != sp.get_position():
                        sp.set_position(pos)
            op = self.outer_paned
            if op is not None:
                h = op.get_height()
                if h > 1:
                    upper_min = LAYER_PANE_MIN_HEIGHT + FX_PANE_MIN_HEIGHT + PANED_HANDLE
                    if not self._outer_sized:
                        self._outer_sized = True
                        pos = clamp_paned_position(int(round(h * 0.58)), h,
                                                   upper_min, EDITOR_PANE_MIN_HEIGHT)
                    else:
                        pos = clamp_paned_position(op.get_position(), h,
                                                   upper_min, EDITOR_PANE_MIN_HEIGHT)
                    if pos != op.get_position():
                        op.set_position(pos)
            up = self.upper_paned
            if up is not None:
                h = up.get_height()
                if h > 1:
                    if not self._upper_sized:
                        self._upper_sized = True
                        pos = clamp_paned_position(int(round(h * 0.5)), h,
                                                   LAYER_PANE_MIN_HEIGHT, FX_PANE_MIN_HEIGHT)
                    else:
                        pos = clamp_paned_position(up.get_position(), h,
                                                   LAYER_PANE_MIN_HEIGHT, FX_PANE_MIN_HEIGHT)
                    if pos != up.get_position():
                        up.set_position(pos)
        finally:
            self._clamping_paneds = False
        return False

    def _on_lock_toggle(self, key, active):
        self.config[key] = bool(active)
        self.update_shader()

    def _on_autostart_toggle(self, sw, pspec):
        if self._updating_ui:
            return
        active = sw.get_active()
        self.config["autostart_enabled"] = active
        self._toggle_autostart(active)

    def _update_layer_order_buttons(self):
        if not hasattr(self, "layer_up_btn"):
            return
        if self.selected_node != "layer":
            self.layer_up_btn.set_sensitive(False)
            self.layer_down_btn.set_sensitive(False)
            return
        idx = self.selected_layer_idx
        n = len(self.config.get("layers", []))
        self.layer_up_btn.set_sensitive(0 < idx < n)
        self.layer_down_btn.set_sensitive(0 <= idx < n - 1)

    def do_activate(self):
        load_stylesheet()
        if self.win is not None:
            self.win.present()
            self._check_stale_daemon()
            return
        self._updating_ui = True
        self._build_ui()
        self._updating_ui = False
        if self.config.get("autostart_enabled"):
            self.start_btn.set_label("Reload")
            self.start_btn.set_sensitive(True)
            self.stop_btn.set_sensitive(False)
        self.preview_manager = PreviewManager(
            self.on_preview_frame, bounds=self._preview_bounds,
            on_state_change=self.on_preview_state)
        self.preview_manager.start()
        self._update_preview_active()
        if not self._preview_visibility_timer_id:
            self._preview_visibility_timer_id = GLib.timeout_add(250, self._poll_preview_visibility)
        self._write_engine_json()
        self._flush_shader()
        self._check_stale_daemon()
        GLib.idle_add(lambda: (self._auto_depth_backfill(), False)[1])

if __name__ == "__main__":
    if not gtk_version_supported(Gtk.get_major_version(), Gtk.get_minor_version()):
        print(f"Asciiscape requires GTK 4.10 or newer (found {Gtk.get_major_version()}.{Gtk.get_minor_version()}).", file=sys.stderr)
        sys.exit(1)
    app = AsciiscapeApp()
    try:
        app.run(None)
    except KeyboardInterrupt:
        pass
