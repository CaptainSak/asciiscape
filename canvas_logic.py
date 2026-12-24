import math
import copy

class DragMode:
    NONE = 0
    MOVE = 1
    RESIZE_TL = 2
    RESIZE_TR = 3
    RESIZE_BL = 4
    RESIZE_BR = 5
    PAN = 6

class CanvasLogic:
    def __init__(self, monitor_geometry):
        self.monitor_geometry = monitor_geometry
        self.zoom = 1.0
        self.pan_x = 0.0
        self.pan_y = 0.0
        self.update_bounds()

    def update_bounds(self):
        if not self.monitor_geometry:
            self.min_x, self.min_y = 0, 0
            self.width, self.height = 1920, 1080
            return
        
        self.min_x = min(m["x"] for m in self.monitor_geometry.values())
        self.min_y = min(m["y"] for m in self.monitor_geometry.values())
        max_x = max(m["x"] + m["w"] for m in self.monitor_geometry.values())
        max_y = max(m["y"] + m["h"] for m in self.monitor_geometry.values())
        self.width = max_x - self.min_x
        self.height = max_y - self.min_y

    def get_transform(self, widget_w, widget_h):
        if widget_w <= 1 or widget_h <= 1:
            return 1.0, 0.0, 0.0
        # Base scale fits the monitors exactly at zoom 1.0
        base_scale = min(widget_w / self.width, widget_h / self.height)
        scale = base_scale * self.zoom
        # Center based on widget size, canvas size, and user pan
        ox = (widget_w - self.width * scale) / 2 + self.pan_x
        oy = (widget_h - self.height * scale) / 2 + self.pan_y
        return scale, ox, oy

    def canvas_to_widget(self, cx, cy, cw, ch, widget_w, widget_h):
        scale, ox, oy = self.get_transform(widget_w, widget_h)
        return (ox + (cx - self.min_x) * scale, oy + (cy - self.min_y) * scale, cw * scale, ch * scale)

    def widget_to_canvas(self, wx, wy, widget_w, widget_h):
        scale, ox, oy = self.get_transform(widget_w, widget_h)
        if scale == 0: return 0, 0
        return (wx - ox) / scale + self.min_x, (wy - oy) / scale + self.min_y

    def hit_test(self, wx, wy, widget_w, widget_h, layers, selected_idx):
        cx, cy = self.widget_to_canvas(wx, wy, widget_w, widget_h)
        threshold = 20

        # 1. Check handles of the currently selected layer FIRST
        if selected_idx >= 0:
            layer = layers[selected_idx]
            lx, ly, lw, lh = self.canvas_to_widget(layer["x"], layer["y"], layer["w"], layer["h"], widget_w, widget_h)
            
            if math.hypot(wx - lx, wy - ly) < threshold: return DragMode.RESIZE_TL, selected_idx
            if math.hypot(wx - (lx+lw), wy - ly) < threshold: return DragMode.RESIZE_TR, selected_idx
            if math.hypot(wx - lx, wy - (ly+lh)) < threshold: return DragMode.RESIZE_BL, selected_idx
            if math.hypot(wx - (lx+lw), wy - (ly+lh)) < threshold: return DragMode.RESIZE_BR, selected_idx

        # 2. Check if inside any layer: index 0 is the top of the stack
        # (the engine blends 3 -> 0, so index 0 ends on top). Scan top-down.
        for i in range(len(layers)):
            layer = layers[i]
            if not layer.get("image"): continue
            
            if layer["x"] <= cx <= layer["x"] + layer["w"] and layer["y"] <= cy <= layer["y"] + layer["h"]:
                return DragMode.MOVE, i

        return DragMode.NONE, -1

    def apply_drag(self, mode, start_layer, dx, dy, widget_w, widget_h, shift_pressed):
        layer = copy.deepcopy(start_layer)
        scale, ox, oy = self.get_transform(widget_w, widget_h)
        cdx = dx / scale
        cdy = dy / scale

        # Minimum visible amount before clamping
        min_visible = 50 

        if mode == DragMode.MOVE:
            layer["x"] = int(start_layer["x"] + cdx)
            layer["y"] = int(start_layer["y"] + cdy)
            
            # Clamp X
            max_x = self.min_x + self.width - min_visible
            min_x = self.min_x - layer["w"] + min_visible
            layer["x"] = max(min_x, min(max_x, layer["x"]))
            
            # Clamp Y
            max_y = self.min_y + self.height - min_visible
            min_y = self.min_y - layer["h"] + min_visible
            layer["y"] = max(min_y, min(max_y, layer["y"]))

        elif mode in (DragMode.RESIZE_TL, DragMode.RESIZE_TR, DragMode.RESIZE_BL, DragMode.RESIZE_BR):
            ratio = start_layer["w"] / start_layer["h"] if start_layer["h"] > 0 else 1.0
            
            if mode in (DragMode.RESIZE_TL, DragMode.RESIZE_BL):
                layer["x"] = int(start_layer["x"] + cdx)
                layer["w"] = int(start_layer["w"] - cdx)
            else:
                layer["w"] = int(start_layer["w"] + cdx)
                
            if mode in (DragMode.RESIZE_TL, DragMode.RESIZE_TR):
                layer["y"] = int(start_layer["y"] + cdy)
                layer["h"] = int(start_layer["h"] - cdy)
            else:
                layer["h"] = int(start_layer["h"] + cdy)
                
            if shift_pressed:
                if abs(cdx) > abs(cdy):
                    layer["h"] = int(layer["w"] / ratio)
                else:
                    layer["w"] = int(layer["h"] * ratio)

        layer["w"] = max(20, layer["w"])
        layer["h"] = max(20, layer["h"])
        return layer
