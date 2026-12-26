"""GTK-free workspace model: manifest metadata, config migration, stack spec
emission and stale-daemon helpers. Imported by gui.py and unit tests."""
import copy
import json
import os
import shutil
import subprocess
from decimal import Decimal, ROUND_HALF_UP

from layer_ids import ensure_layer_ids, sanitize_layers

CONFIG_VERSION = 2
MAX_LAYERS = 4


def _clean_step_float(x):
    # Float-safe cleanup: removes 0.30000000000000004 style noise, keeps -0.0 at 0.0.
    r = round(float(x), 10)
    return 0.0 if r == 0.0 else r


def round_to_step(value, lo, hi, step):
    """Round value to the nearest multiple of step (grid anchored at lo),
    clamped to [lo, hi], float-safe (decimal rounding of the str value, so
    0.015 @ 0.01 -> 0.02 and 0.3 stays exactly 0.3)."""
    v = float(value); lo = float(lo); hi = float(hi); step = float(step)
    if v < lo:
        v = lo
    if v > hi:
        v = hi
    if step <= 0.0:
        return _clean_step_float(v)
    dv = Decimal(str(v)); dlo = Decimal(str(lo)); dhi = Decimal(str(hi)); ds = Decimal(str(step))
    k = ((dv - dlo) / ds).quantize(Decimal("1"), rounding=ROUND_HALF_UP)
    q = dlo + k * ds
    if q < dlo:
        q = dlo
    if q > dhi:
        q = dhi
    return _clean_step_float(float(q))


def snap_slider_value(v, lo, hi, step):
    """User-interaction slider quantizer.

    - round to the nearest declared step multiple (float-safe, grid anchored at lo),
    - snap to exact 0.0 when |v| is within 2 steps of 0 and the range spans 0
      (lo <= 0 <= hi); no snapping at any other bound, no percentage zones,
    - clamp to [lo, hi].
    Programmatic loads / preset application / reset do not call this.
    """
    v = float(v); lo = float(lo); hi = float(hi); step = float(step)
    if v < lo:
        v = lo
    if v > hi:
        v = hi
    if step <= 0.0:
        return _clean_step_float(v)
    eps = 1e-9 * max(1.0, abs(lo), abs(hi), abs(step))
    if lo <= 0.0 <= hi and abs(v) <= 2.0 * step + eps:
        return 0.0
    return round_to_step(v, lo, hi, step)


def slider_at_default(v, default, step):
    """True when v is at the slider default within step tolerance (1% of
    step, float-safe). Off-grid stored values remain resettable."""
    tol = max(abs(float(step)) * 0.01, 1e-9) if step else 1e-9
    return abs(float(v) - float(default)) <= tol


LAYER_DEFAULTS = {
    "id": "", "image": "", "depth_image": "", "x": 0, "y": 0, "w": 300, "h": 200,
    "zoom": 1.0, "pan_x": 0.0, "pan_y": 0.0, "parallax_str": 0.01,
    "rotation": 0.0, "blend": 0, "opacity": 1.0, "inflate": 0.0,
    "brightness": 1.0, "contrast": 1.0, "saturation": 1.0, "gamma": 1.0,
    "hue_shift": 0.0, "invert": False,
    "duotone_enabled": False, "duotone_intensity": 1.0,
    "duotone_shadow_hex": "#000000", "duotone_high_hex": "#ffffff",
    "modules": [],
}

PRESENTATION_KEYS = ("charset", "font", "cell", "aspect", "max_cells", "weight", "fill",
                     "background", "shape", "dither", "palette")
ENGINE_KEYS = ("fps", "idle_fps", "quality", "pointer", "speed", "clicks")
UI_KEYS = ("autostart_enabled", "lock_layers", "lock_monitors", "auto_depth")

PRESENTATION_DEFAULTS = {
    "charset": " .:-=+*#%@", "font": "JetBrains Mono, monospace",
    "cell": 8.0, "aspect": 0.55, "max_cells": 40000.0, "weight": 400.0,
    "fill": 0.15, "background": "#000000", "shape": 0, "dither": 0, "palette": "",
}
ENGINE_DEFAULTS = {"fps": 24.0, "idle_fps": 12.0, "quality": 1.0, "pointer": 1.0, "speed": 1.0, "clicks": False}
UI_DEFAULTS = {"autostart_enabled": False, "lock_layers": False, "lock_monitors": False,
               "auto_depth": True}

BLEND_NAMES = ["normal", "add", "multiply", "screen", "overlay", "difference"]
BLEND_LABELS = ["Normal", "Add", "Multiply", "Screen", "Overlay", "Difference"]

KNOWN_V2_KEYS = set(PRESENTATION_KEYS) | set(ENGINE_KEYS) | set(UI_KEYS) | {
    "config_version", "layers", "master", "stack", "monitor_layout",
}


def set_layer_image(layer, new_path):
    """Assign a layer's image path, clearing stale depth whenever the image changes.

    Returns True when the layer was modified. If the image path is unchanged the
    existing depth_image is preserved; any different path (including clearing to
    "") clears depth_image so auto-generation starts from a clean slate.
    """
    if not isinstance(layer, dict):
        return False
    old = layer.get("image", "")
    if old == new_path:
        return False
    layer["image"] = new_path
    layer["depth_image"] = ""
    return True


def load_manifest(lib_dir):
    """Load wallpapers/specs/stack/modules.json (modules + fixed metadata)."""
    path = os.path.join(lib_dir, "stack", "modules.json")
    with open(path, "r") as f:
        data = json.load(f)
    mods = {m["id"]: m for m in data.get("modules", [])}
    fixed = data.get("fixed", [])
    return {"raw": data, "modules": data.get("modules", []),
            "modules_by_id": mods, "fixed": fixed}


def module_defaults(manifest, module_id):
    m = manifest["modules_by_id"][module_id]
    out = {}
    for p in m["params"]:
        out[p["id"]] = p["default"]
    return out


def fixed_defaults(manifest):
    return {f["id"]: f["default"] for f in manifest["fixed"]}


def _sanitize_stack(raw_stack):
    stack_in = raw_stack if isinstance(raw_stack, dict) else {}
    out = {"parallax_enabled": bool(stack_in.get("parallax_enabled", True))}
    dev = stack_in.get("audio_device")
    if isinstance(dev, str) and dev.strip():
        out["audio_device"] = dev.strip()
    return out


def _clamp_param(manifest, module_id, param_id, value):
    m = manifest["modules_by_id"][module_id]
    p = next((p for p in m["params"] if p["id"] == param_id), None)
    if p is None:
        return value
    t = p["type"]
    if t == "bool":
        return bool(value)
    if t == "float":
        try:
            v = float(value)
        except (TypeError, ValueError):
            return p["default"]
        if p.get("min") is not None:
            v = max(float(p["min"]), v)
        if p.get("max") is not None:
            v = min(float(p["max"]), v)
        return v
    if t in ("int", "enum"):
        try:
            v = int(round(float(value)))
        except (TypeError, ValueError):
            v = int(p["default"])
        if t == "enum":
            vals = [o["value"] for o in p["options"]]
            return v if v in vals else int(p["default"])
        return max(int(p["min"]), min(int(p["max"]), v))
    if t == "colour":
        if isinstance(value, str) and len(value) == 7 and value[0] == "#":
            try:
                int(value[1:], 16)
                return value.lower()
            except ValueError:
                pass
        return p["default"]
    return value


def _make_module(manifest, module_id):
    m = manifest["modules_by_id"][module_id]
    inst = {
        "type": module_id,
        "enabled": True,
        "params": module_defaults(manifest, module_id),
    }
    if m["kind"] == "contribution":
        inst["blend"] = 0
    inst["data"] = "previous"
    inst["amount"] = 1.0
    if m.get("usesDirection"):
        inst["direction"] = 0.0
    return inst


def new_module_instance(manifest, module_id):
    """Fresh module instance with manifest defaults."""
    return _make_module(manifest, module_id)


def _sanitize_v2_layers(raw_layers, manifest):
    layers = sanitize_layers(copy.deepcopy(raw_layers), LAYER_DEFAULTS, MAX_LAYERS)
    for layer in layers:
        mods = layer.get("modules")
        layer["modules"] = [copy.deepcopy(m) for m in mods] if isinstance(mods, list) else []
        try:
            op = float(layer.get("opacity", 1.0))
        except (TypeError, ValueError):
            op = 1.0
        layer["opacity"] = max(0.0, min(1.0, op))
        # Keep stored rotation (radians) exactly as-is.
        try:
            layer["rotation"] = float(layer.get("rotation", 0.0))
        except (TypeError, ValueError):
            layer["rotation"] = 0.0
        try:
            inf = float(layer.get("inflate", 0.0))
        except (TypeError, ValueError):
            inf = 0.0
        layer["inflate"] = max(0.0, min(1.0, inf))
        for m in layer["modules"]:
            if isinstance(m, dict):
                _normalize_module_instance(m, manifest)
    return layers


def _legacy_layout_value(params):
    """Map old visualizer mirror/side params to the Spectrum Layout enum.

    0 = mirrored bass edges (old mirror=true, side=Left); 1 = mirrored treble
    edges (true, Right); 2 = linear bass left (false, Left); 3 = linear bass
    right (false, Right).
    """
    m_raw = params.get("mirror", True)
    if isinstance(m_raw, str):
        mb = m_raw.strip().lower() not in ("0", "false", "no", "off", "")
    else:
        try:
            mb = bool(float(m_raw))
        except (TypeError, ValueError):
            mb = True
    s_raw = params.get("side", 0)
    if isinstance(s_raw, str):
        sb = s_raw.strip().lower() in ("1", "right", "true")
    else:
        try:
            sb = int(round(float(s_raw))) == 1
        except (TypeError, ValueError):
            sb = False
    return (0 if mb else 2) + (1 if sb else 0)


def _normalize_module_instance(inst, manifest):
    mid = inst.get("type")
    if mid not in manifest["modules_by_id"]:
        return
    mdef = manifest["modules_by_id"][mid]
    inst.setdefault("enabled", True)
    inst.setdefault("data", "previous")
    inst.setdefault("amount", 1.0)
    if mdef["kind"] == "contribution":
        inst.setdefault("blend", 0)
    else:
        inst.pop("blend", None)
    params = inst.get("params") if isinstance(inst.get("params"), dict) else {}
    # Migrate old visualizer mirror/side into the layout enum before
    # removed keys are dropped; removed params (softness, reach,
    # highlight_enabled, highlight_color) drop silently and new params get
    # manifest defaults.
    if mid == "visualizer" and "layout" not in params and (
            "mirror" in params or "side" in params):
        params = dict(params)
        params["layout"] = _legacy_layout_value(params)
    full = module_defaults(manifest, mid)
    for k, v in params.items():
        if k in full:
            full[k] = _clamp_param(manifest, mid, k, v)
    inst["params"] = full
    if mdef.get("usesDirection"):
        inst.setdefault("direction", 0.0)
    else:
        inst.pop("direction", None)


def _sanitize_v2_master(raw_master, manifest):
    if not isinstance(raw_master, dict):
        raw_master = {}
    fixed_in = raw_master.get("fixed") if isinstance(raw_master.get("fixed"), dict) else {}
    fixed = {}
    for f in manifest["fixed"]:
        fid = f["id"]
        val = fixed_in.get(fid, f["default"])
        if f["type"] == "bool":
            fixed[fid] = bool(val)
        else:
            try:
                v = float(val)
            except (TypeError, ValueError):
                v = float(f["default"])
            fixed[fid] = max(float(f["min"]), min(float(f["max"]), v))
    mods = raw_master.get("modules") if isinstance(raw_master.get("modules"), list) else []
    out_mods = []
    for m in mods:
        if not isinstance(m, dict):
            continue
        m = copy.deepcopy(m)
        _normalize_module_instance(m, manifest)
        if m.get("type") in manifest["modules_by_id"]:
            out_mods.append(m)
    return {"modules": out_mods, "fixed": fixed}


def migrate_config(raw, manifest):
    """Return a current-format config/preset. Legacy configs and presets are
    discarded and replaced with fresh defaults (empty workspace); current
    configs are sanitized and preserved. Idempotent.

    Returns (config_v2, report). Never mutates raw.
    """
    raw = copy.deepcopy(raw) if isinstance(raw, dict) else {}
    report = {
        "migrated": False,
        "from_version": raw.get("config_version", 1),
        "unknown_keys": [],
        "dropped_keys": [],
        "added_modules": [],
        "notes": [],
    }
    is_v2 = raw.get("config_version") == CONFIG_VERSION and isinstance(raw.get("master"), dict) \
        and isinstance(raw.get("stack"), dict) and isinstance(raw.get("layers"), list)

    if not is_v2:
        # Out with the old: legacy configs/presets are not migrated. Start from
        # fresh defaults: empty layers, empty Global Layer, manifest fixed defaults.
        report["migrated"] = True
        report["dropped_keys"] = sorted(raw.keys())
        report["notes"].append(
            "legacy config/preset discarded; fresh defaults (empty Global Layer modules and layers)")
        out = {}
        for k, v in PRESENTATION_DEFAULTS.items():
            out[k] = v
        for k, v in ENGINE_DEFAULTS.items():
            out[k] = v
        for k, v in UI_DEFAULTS.items():
            out[k] = v
        out["auto_depth"] = True
        out["config_version"] = CONFIG_VERSION
        out["layers"] = _sanitize_v2_layers([], manifest)
        out["master"] = {"modules": [], "fixed": fixed_defaults(manifest)}
        out["stack"] = {"parallax_enabled": True}
        return out, report

    out = {}
    # Common presentation/engine/UI keys with defaults.
    for k, v in PRESENTATION_DEFAULTS.items():
        out[k] = raw.get(k, v)
    for k, v in ENGINE_DEFAULTS.items():
        out[k] = raw.get(k, v)
    for k, v in UI_DEFAULTS.items():
        rv = raw.get(k, v)
        if isinstance(rv, bool):
            out[k] = rv
        elif isinstance(rv, (int, float)) and not isinstance(rv, bool):
            out[k] = bool(rv)
        else:
            out[k] = v
    _ad = raw.get("auto_depth", True)
    out["auto_depth"] = _ad if isinstance(_ad, bool) else (bool(_ad) if isinstance(_ad, (int, float)) else True)
    out["config_version"] = CONFIG_VERSION

    if "null" in raw:
        report["dropped_keys"].append("null")
    if "monitor_layout" in raw and isinstance(raw["monitor_layout"], dict):
        out["monitor_layout"] = copy.deepcopy(raw["monitor_layout"])

    for k in raw:
        # Old pause_fullscreen key (per-monitor fullscreen pause is always on
        # now) is dropped silently.
        if k in ("null", "monitor_layout", "config_version", "pause_fullscreen"):
            continue
        if k in PRESENTATION_KEYS or k in ENGINE_KEYS or k in UI_KEYS:
            continue
        if k in ("layers", "master", "stack"):
            continue
        # unknown key: drop and report explicitly
        report["unknown_keys"].append(k)
        report["dropped_keys"].append(k)

    out["layers"] = _sanitize_v2_layers(raw.get("layers"), manifest)
    out["master"] = _sanitize_v2_master(raw.get("master"), manifest)
    out["stack"] = _sanitize_stack(raw.get("stack"))
    report["from_version"] = CONFIG_VERSION
    return out, report


def _emit_module(inst, manifest):
    mid = inst.get("type")
    if mid not in manifest["modules_by_id"]:
        return None
    mdef = manifest["modules_by_id"][mid]
    out = {"type": mid, "enabled": bool(inst.get("enabled", True))}
    m = _make_module(manifest, mid)
    m.update(copy.deepcopy(inst))
    _normalize_module_instance(m, manifest)
    params = {}
    for p in mdef["params"]:
        pid = p["id"]
        v = m.get("params", {}).get(pid, p["default"])
        v = _clamp_param(manifest, mid, pid, v)
        if p["type"] == "bool":
            params[pid] = bool(v)
        elif p["type"] in ("int", "enum"):
            params[pid] = int(v)
        elif p["type"] == "float":
            params[pid] = float(v)
        else:
            params[pid] = str(v)
    out["params"] = params
    out["amount"] = float(m.get("amount", 1.0))
    out["data"] = "source" if m.get("data") == "source" else "previous"
    if mdef["kind"] == "contribution":
        blend = m.get("blend", 0)
        if isinstance(blend, str):
            out["blend"] = blend if blend in BLEND_NAMES else "normal"
        else:
            try:
                bi = int(blend)
            except (TypeError, ValueError):
                bi = 0
            bi = max(0, min(5, bi))
            out["blend"] = BLEND_NAMES[bi]
    else:
        out.pop("blend", None)
    if mdef.get("usesDirection"):
        out["direction"] = float(m.get("direction", 0.0))
    return out


def emit_stack_spec(config, monitor_geometry, manifest):
    """Emit the versioned stack spec JSON dict consumed by the engine."""
    layers = copy.deepcopy(config.get("layers", []))
    ensure_layer_ids(layers)
    spec = {
        "stack": {
            "version": 1,
            "parallax_enabled": bool(config.get("stack", {}).get("parallax_enabled", True)),
        },
        "charset": config.get("charset", PRESENTATION_DEFAULTS["charset"]),
        "font": config.get("font", PRESENTATION_DEFAULTS["font"]),
        "cell": float(config.get("cell", PRESENTATION_DEFAULTS["cell"])),
        "aspect": float(config.get("aspect", PRESENTATION_DEFAULTS["aspect"])),
        "maxCells": float(config.get("max_cells", PRESENTATION_DEFAULTS["max_cells"])),
        "weight": float(config.get("weight", PRESENTATION_DEFAULTS["weight"])),
        "fill": float(config.get("fill", PRESENTATION_DEFAULTS["fill"])),
        "background": config.get("background", PRESENTATION_DEFAULTS["background"]),
        "shape": int(config.get("shape", 0)),
        "dither": int(config.get("dither", 0)),
        "layout": [],
        "layers": [],
    }
    _dev = config.get("stack", {}).get("audio_device") if isinstance(config.get("stack"), dict) else None
    if isinstance(_dev, str) and _dev.strip():
        spec["stack"]["audio_device"] = _dev.strip()
    palette = config.get("palette", "")
    if isinstance(palette, str):
        palette = [c.strip() for c in palette.split(",") if c.strip()]
    if isinstance(palette, list) and palette:
        spec["palette"] = [str(c).strip() for c in palette if str(c).strip()]
    for name, geo in (monitor_geometry or {}).items():
        spec["layout"].append({"name": name, "x": geo["x"], "y": geo["y"], "w": geo["w"], "h": geo["h"]})
    for layer in layers:
        if not layer.get("image"):
            continue
        lmods = []
        for inst in layer.get("modules", []):
            em = _emit_module(inst, manifest) if isinstance(inst, dict) else None
            if em:
                lmods.append(em)
        spec["layers"].append({
            "id": layer.get("id", ""),
            "image": layer["image"],
            "depth_image": layer.get("depth_image", ""),
            "rect": [layer.get("x", 0), layer.get("y", 0), layer.get("w", 300), layer.get("h", 200)],
            "transform": [layer.get("zoom", 1.0), layer.get("pan_x", 0.0),
                          layer.get("pan_y", 0.0), layer.get("parallax_str", 0.01)],
            "rotation": float(layer.get("rotation", 0.0)),
            "opacity": max(0.0, min(1.0, float(layer.get("opacity", 1.0)))),
            "inflate": max(0.0, min(1.0, float(layer.get("inflate", 0.0)))),
            "blend": int(layer.get("blend", 0)),
            "brightness": layer.get("brightness", 1.0),
            "contrast": layer.get("contrast", 1.0),
            "saturation": layer.get("saturation", 1.0),
            "gamma": layer.get("gamma", 1.0),
            "hue_shift": layer.get("hue_shift", 0.0),
            "invert": bool(layer.get("invert", False)),
            "duotone_enabled": bool(layer.get("duotone_enabled", False)),
            "duotone_intensity": layer.get("duotone_intensity", 1.0),
            "duotone_shadow": layer.get("duotone_shadow_hex", "#000000"),
            "duotone_high": layer.get("duotone_high_hex", "#ffffff"),
            "modules": lmods,
        })
    master_in = config.get("master", {}) if isinstance(config.get("master"), dict) else {}
    master_mods = []
    for inst in master_in.get("modules", []):
        em = _emit_module(inst, manifest) if isinstance(inst, dict) else None
        if em:
            master_mods.append(em)
    fixed_in = master_in.get("fixed", {}) if isinstance(master_in.get("fixed"), dict) else {}
    fixed = {}
    for f in manifest["fixed"]:
        fid = f["id"]
        val = fixed_in.get(fid, f["default"])
        fixed[fid] = bool(val) if f["type"] == "bool" else float(val)
    spec["master"] = {"fixed": fixed, "modules": master_mods}
    return spec


# ---- Compositor-agnostic monitoring/audio/UI helpers --------------------------------------

AUDIO_SERVICE_UNITS = ("pipewire.service", "pipewire-pulse.service",
                       "wireplumber.service", "pulseaudio.service")


def parse_print_layout(text):
    """Parse `asciiscape-engine --print-layout` JSON into monitor_geometry dict
    {name: {x, y, w, h, id}}. Returns {} on malformed input."""
    try:
        data = json.loads(text)
    except (TypeError, ValueError):
        return {}
    if not isinstance(data, list):
        return {}
    out = {}
    for m in data:
        if not isinstance(m, dict):
            continue
        name = m.get("name")
        if not isinstance(name, str) or not name:
            continue
        try:
            out[name] = {"x": float(m.get("x", 0.0)), "y": float(m.get("y", 0.0)),
                         "w": float(m.get("w", 0.0)), "h": float(m.get("h", 0.0)), "id": -1}
        except (TypeError, ValueError):
            continue
    return out


# Fixed systemd resource policy for the generated user unit, identical for
# every renderer: daily restart plus a 300M memory cap. MemoryHigh equals
# MemoryMax so the cap is enforced without a reclaim phase; Restart=always
# brings the engine back if the hard cap is ever reached.
SERVICE_MEMORY_MAX_MB = 300
SERVICE_MEMORY_HIGH_MB = 300
SERVICE_RUNTIME_MAX_SEC = 86400


def service_unit_text(exec_start, after_units):
    """Return the generated systemd user unit text for the background service."""
    return f"""[Unit]
Description=Asciiscape Wallpaper Engine
After={' '.join(after_units)}
PartOf=graphical-session.target
StartLimitIntervalSec=300
StartLimitBurst=10

[Service]
ExecStart={exec_start}
Restart=always
RestartSec=0

# Fixed limits for the background engine: a daily restart and a 300M memory cap.
# MemoryHigh equals MemoryMax on purpose: the footprint is almost entirely
# anonymous, so reclaiming would just slow rendering before the hard cap.
MemoryHigh={SERVICE_MEMORY_HIGH_MB}M
MemoryMax={SERVICE_MEMORY_MAX_MB}M
RuntimeMaxSec={SERVICE_RUNTIME_MAX_SEC}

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


def detect_audio_service_units(unit_dirs=None):
    """Return installed audio service unit names (in canonical order) among the
    standard user unit directories; used to add ordering hints to the generated
    asciiscape.service without hard-depending on PipeWire."""
    if unit_dirs is None:
        home = os.path.expanduser("~")
        unit_dirs = [os.path.join(home, ".config", "systemd", "user"),
                     "/etc/systemd/user", "/usr/lib/systemd/user", "/lib/systemd/user"]
    return [u for u in AUDIO_SERVICE_UNITS
            if any(os.path.exists(os.path.join(d, u)) for d in unit_dirs)]


def should_poll_fullscreen(hyprctl_available, pause_target_ready):
    """Always-on per-monitor fullscreen pause gating: poll whenever the Hyprland
    hyprctl backend is available AND a pause target (engine stdin pipe or the
    daemon preview socket) exists. There is no user on/off toggle."""
    return bool(hyprctl_available) and bool(pause_target_ready)


def fullscreen_monitor_names(monitors, clients, known_names):
    """Return the set of known monitor names that currently host a fullscreen
    client.

    `hyprctl clients -j` reports each client's `monitor` as a numeric monitor
    id, while monitor_geometry / engine outputs are keyed by output name
    ("DP-2", "HDMI-A-1", ...). Build the id -> name map from `hyprctl
    monitors -j` and translate; unknown ids or monitors not in known_names are
    ignored. Handles single/dual monitor, multiple fullscreen clients on one
    monitor and malformed entries."""
    id_to_name = {}
    for m in monitors or ():
        if not isinstance(m, dict):
            continue
        mid = m.get("id")
        name = m.get("name")
        if isinstance(mid, int) and not isinstance(mid, bool) and isinstance(name, str) and name:
            id_to_name[mid] = name
    known = set(known_names or ())
    paused = set()
    for c in clients or ():
        if not isinstance(c, dict):
            continue
        fs = c.get("fullscreen", 0)
        fs_client = c.get("fullscreenClient", 0)
        try:
            fs_val = int(fs) if fs not in (None, "") else 0
        except (TypeError, ValueError):
            fs_val = 0
        try:
            fsc_val = int(fs_client) if fs_client not in (None, "") else 0
        except (TypeError, ValueError):
            fsc_val = 0
        if fs_val <= 0 and fsc_val <= 0:
            continue
        mid = c.get("monitor")
        if isinstance(mid, bool):
            continue
        name = id_to_name.get(mid)
        if name is None and isinstance(mid, str) and mid in known:
            name = mid
        if name in known:
            paused.add(name)
    return paused


def copy_via_wl_copy(text, which=None, runner=None):
    """Copy `text` with wl-copy (wl-clipboard). Returns (ok, detail).

    wl-copy forks a background process that owns the selection and inherits
    stdout/stderr, so child pipe capture must NOT be used (a PIPE hangs until
    the selection owner exits). stdout/stderr are redirected to DEVNULL and
    success is decided by the return code."""
    which = which or shutil.which
    run = runner or subprocess.run
    exe = which("wl-copy")
    if not exe:
        return False, "wl-copy not found"
    try:
        r = run([exe], input=text, text=True, stdout=subprocess.DEVNULL,
                stderr=subprocess.DEVNULL, timeout=5)
    except Exception as e:
        return False, f"wl-copy failed: {e}"
    rc = getattr(r, "returncode", 1)
    if rc != 0:
        return False, f"wl-copy exited {rc}"
    return True, "wl-copy"


def copy_to_clipboard(text, gdk_set=None, which=None, runner=None):
    """Copy diagnostics text to the clipboard: try wl-copy first, and only
    fall back to the GTK/GDK clipboard when wl-copy is unavailable or fails.
    Returns (ok, detail); detail names the method on success or both failures."""
    ok, detail = copy_via_wl_copy(text, which=which, runner=runner)
    if ok:
        return True, "wl-copy"
    if gdk_set is None:
        return False, detail
    try:
        gok, gdetail = gdk_set(text)
    except Exception as e:
        gok, gdetail = False, str(e)
    if gok:
        return True, gdetail or "Gdk.Clipboard"
    return False, f"{detail}; Gdk.Clipboard: {gdetail or 'failed'}"


def gtk_version_supported(major, minor, minimum=(4, 10)):
    try:
        return (int(major), int(minor)) >= tuple(minimum)
    except (TypeError, ValueError):
        return False


# ---- stale daemon helpers (pure, unit-tested) ---------------------------------------------

def parse_proc_start_epoch(stat_text, btime_seconds, clk_tck):
    """Process start epoch from /proc/<pid>/stat field 22 plus /proc/stat btime."""
    try:
        rest = stat_text.rsplit(")", 1)[1].split()
        ticks = int(rest[19])       # field 22 overall; after comm field 2, index 19
        return float(btime_seconds) + ticks / float(clk_tck)
    except (IndexError, ValueError):
        return None


def service_binary_is_stale(active_state, binary_mtime, service_start_epoch, tolerance=0.0):
    """True only when the service is active and the installed binary is newer."""
    if active_state != "active":
        return False
    if service_start_epoch is None or binary_mtime is None:
        return False
    return float(binary_mtime) > float(service_start_epoch) + float(tolerance)
