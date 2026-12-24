"""Stable layer ids and order-preserving layer helpers (no GTK imports)."""
import re
import secrets

LAYER_ID_RE = re.compile(r"^[0-9a-f]{8}$")


def new_layer_id(existing=None):
    """Return a fresh 8-hex-character layer id not present in existing."""
    taken = set(existing or ())
    while True:
        candidate = secrets.token_hex(4)
        if candidate not in taken:
            return candidate


def is_valid_layer_id(value):
    return isinstance(value, str) and LAYER_ID_RE.match(value) is not None


def ensure_layer_ids(layers):
    """Assign/preserve stable ids on layer dicts in place; returns layers."""
    seen = set()
    # Preserve every valid, unique id before generating replacements so a
    # regenerated id can never collide with a later existing one.
    for layer in layers:
        lid = layer.get("id")
        if is_valid_layer_id(lid) and lid not in seen:
            seen.add(lid)
        else:
            layer.pop("id", None)
    for layer in layers:
        if not is_valid_layer_id(layer.get("id")):
            lid = new_layer_id(seen)
            layer["id"] = lid
            seen.add(lid)
    return layers


def sanitize_layers(raw_layers, default_layer, max_layers):
    """Return exactly max_layers merged dicts, padded from default_layer, with ids."""
    raw = raw_layers if isinstance(raw_layers, list) else []
    out = []
    for i in range(max_layers):
        if i < len(raw) and isinstance(raw[i], dict):
            merged = dict(default_layer)
            merged.update(raw[i])
            out.append(merged)
        else:
            out.append(dict(default_layer))
    return ensure_layer_ids(out)


def move_layer(layers, index, direction):
    """Swap layer at index with index+direction in place; return new index or None."""
    if index is None or index < 0 or index >= len(layers):
        return None
    target = index + direction
    if target < 0 or target >= len(layers):
        return None
    layers[index], layers[target] = layers[target], layers[index]
    return target
