"""GTK-free background auto-depth controller.

When a layer image is assigned, the GUI calls AutoDepthController.request().
The controller is intentionally framework-agnostic: timing and execution are
injected so it is unit-testable without GTK or ONNX runtime:

  apply_depth(layer_id, path) -> bool     set layer.depth_image and push the spec
  status(text, error=False)               non-fatal status line (footer)
  schedule(delay_ms, fn) -> token         debounce timer (GLib.timeout_add)
  cancel_schedule(token)                  cancel a pending debounce timer
  submit(fn, done)                        run fn() -> cache path, serialized in
                                          a background worker; done(path, error)
                                          runs on the main thread
  current_image(layer_id) -> str          current image path (staleness check)

Behaviour:
- Cache hit: the existing smooth depth map is applied immediately (no timer,
  no worker).
- Miss: debounced per layer; rapid image changes cancel the earlier timer and
  stale results are discarded. The worker queue is serialized at the GUI level.
- Failure/offline/missing runtime: depth_image stays empty (it was cleared when
  the image changed) and a non-fatal status message is shown.
- Opt-out (auto_depth false): request(..., auto_enabled=False) is a no-op; the
  manual Generate Depth button calls request(..., manual=True), which bypasses
  the auto flag and the debounce and only uses the cache if present.
"""
import os
import re

from depth_ai import CACHE_DIR, cache_path_for_image, generate

# Cache-managed generated maps are named depth_<16-hex-key>.png in CACHE_DIR.
_DEPTH_CACHE_FILE = re.compile(r"^depth_[0-9a-f]{16}\.png$")
_ONNX_MISSING_RE = re.compile(r"No module named ['\"]?onnxruntime['\"]?")


def onnx_missing_message(error):
    """Actionable status text when onnxruntime is missing, else None."""
    if _ONNX_MISSING_RE.search(str(error or "")):
        return ("AI depth unavailable: optional python-onnxruntime-cpu is not installed "
                "(install: sudo pacman -S python-onnxruntime-cpu). Alternatives: Export Template "
                "or Select Depth, or the OWL3D Depth Map Generator "
                "(https://owl3d.com/tools/depth-map-generator).")
    return None


def is_cache_managed_depth(depth_path, cache_dir=None):
    """True when depth_path is a generated cache file inside the cache dir."""
    if not depth_path:
        return False
    cache_abs = os.path.realpath(os.path.abspath(cache_dir or CACHE_DIR))
    depth_abs = os.path.realpath(os.path.abspath(depth_path))
    try:
        if os.path.commonpath([cache_abs, depth_abs]) != cache_abs:
            return False
    except ValueError:
        return False
    return bool(_DEPTH_CACHE_FILE.match(os.path.basename(depth_abs)))


def needs_depth(layer, cache_dir=None):
    """True when the layer needs a (new) auto-generated depth map.

    Needs depth when depth_image is empty, or when it points at a cache-managed
    depth_<hash>.png inside the cache dir that is not the current cache key for
    the layer image (e.g. a map stored by an older cache format). User-selected depth files
    outside the cache are never replaced.
    """
    image = layer.get("image")
    if not image:
        return False
    depth = layer.get("depth_image") or ""
    if not depth:
        return True
    if not is_cache_managed_depth(depth, cache_dir):
        return False
    try:
        current = cache_path_for_image(image, cache_dir or CACHE_DIR)
    except OSError:
        return False
    return (os.path.realpath(os.path.abspath(depth)) !=
            os.path.realpath(os.path.abspath(current)))


def backfill_targets(layers, auto_enabled=True, cache_dir=None):
    """Layers missing or holding an outdated cached depth map, for backfill."""
    if not auto_enabled:
        return []
    return [(layer.get("id", ""), layer.get("image", ""))
            for layer in (layers or [])
            if isinstance(layer, dict) and needs_depth(layer, cache_dir)]


class AutoDepthController:
    def __init__(self, apply_depth, status, schedule, cancel_schedule, submit,
                 current_image, cache_dir=None, debounce_ms=300, generate_fn=None,
                 exists_fn=os.path.exists):
        self.apply_depth = apply_depth
        self._status = status
        self._schedule = schedule
        self._cancel = cancel_schedule
        self._submit = submit
        self.current_image = current_image
        self.cache_dir = cache_dir or CACHE_DIR
        self.debounce_ms = debounce_ms
        self.generate_fn = generate_fn
        self._exists = exists_fn
        self._tokens = {}
        self._latest = {}

    def status(self, text, error=False):
        if self._status:
            self._status(text, error)

    def cancel(self, layer_id):
        tok = self._tokens.pop(layer_id, None)
        if tok is not None:
            self._cancel(tok)
        self._latest.pop(layer_id, None)

    def cancel_all(self):
        for lid in list(self._tokens):
            self.cancel(lid)
        self._latest.clear()

    def _cache_path(self, image_path):
        return cache_path_for_image(image_path, self.cache_dir)

    def _apply_if_current(self, layer_id, image_path, depth_path):
        if self.current_image(layer_id) != image_path:
            return False
        if self.apply_depth(layer_id, depth_path):
            self.status("Depth map generated.")
            return True
        return False

    def request(self, layer_id, image_path, auto_enabled=True, manual=False):
        """Schedule depth generation for a layer image.

        Returns "skipped" | "cache" | "scheduled" | "manual-cache" |
        "manual-scheduled".
        """
        self.cancel(layer_id)
        if not image_path:
            return "skipped"
        if not manual and not auto_enabled:
            return "skipped"
        cp = self._cache_path(image_path)
        if self._exists(cp):
            self._apply_if_current(layer_id, image_path, cp)
            return "manual-cache" if manual else "cache"
        self._latest[layer_id] = image_path
        if manual:
            self._start(layer_id, image_path)
            return "manual-scheduled"
        tok = self._schedule(self.debounce_ms,
                             lambda lid=layer_id, ip=image_path: self._start(lid, ip))
        self._tokens[layer_id] = tok
        return "scheduled"

    def _start(self, layer_id, image_path):
        self._tokens.pop(layer_id, None)
        if self._latest.get(layer_id) != image_path:
            return
        cp = self._cache_path(image_path)
        if self._exists(cp):
            self._apply_if_current(layer_id, image_path, cp)
            return

        def job():
            if self.generate_fn is not None:
                res = self.generate_fn(image_path, self.cache_dir)
                return res if res else cp
            return generate(image_path, self.cache_dir)

        def done(path, error):
            self._done(layer_id, image_path, path, error)

        self._submit(job, done)

    def _done(self, layer_id, image_path, path, error):
        if self._latest.get(layer_id) != image_path:
            return   # cancelled or superseded by a newer image
        if error or not path:
            actionable = onnx_missing_message(error)
            self.status(actionable or f"Depth map unavailable (using none): {error or 'no output'}", True)
            return
        self._apply_if_current(layer_id, image_path, path)
