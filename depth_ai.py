#!/usr/bin/env python3
"""Generate a per-layer depth map from an image using Depth Anything V2 Small (ONNX).

Usage:   depth_ai.py <input_image>
Stdout:  the path of the generated grayscale PNG (last line, safe to parse).
Cache:   ~/.cache/asciiscape/depth_<sha256-prefix>.png
Model:   ~/.cache/asciiscape/depth-anything-v2-small.onnx (downloaded on first run, ~27 MB)

The stored map is the smooth, full-gradient depth (1..99 percentile normalized,
518x518 model input, bilinear resize to the original size). The 10-step
cardboard-cutout quantization for parallax now happens in the shaders
(layer_source.glsl / export_base.glsl) so inflation can use the smooth map.
"""
import hashlib
import os
import sys
import urllib.request

import numpy as np
from PIL import Image

CACHE_DIR = os.path.expanduser("~/.cache/asciiscape")
MODEL_PATH = os.path.join(CACHE_DIR, "depth-anything-v2-small.onnx")
# Pinned to a specific Hugging Face repository commit so the file is immutable.
MODEL_COMMIT = "4472b7362082ad9968fee890ca0f1e5aca36b93d"
MODEL_URL = ("https://huggingface.co/onnx-community/depth-anything-v2-small/resolve/"
             + MODEL_COMMIT + "/onnx/model_quantized.onnx")
MODEL_SIZE = 27258801
MODEL_SHA256 = "fcf51f1b230362b28690bb9d1809bf0431f29cad20534e3f589bd7285547f20d"
# Bump when the stored map representation or preprocessing changes. Earlier
# versions stored a 10-step quantized map; this format stores the smooth
# full-gradient map.
DEPTH_CACHE_VERSION = "dav2-smooth-v2"


def cache_key_for_image(input_path):
    """Stable cache key for an image path (content hash + map format version)."""
    h = hashlib.sha256()
    h.update(DEPTH_CACHE_VERSION.encode())
    with open(input_path, "rb") as f:
        for chunk in iter(lambda: f.read(65536), b""):
            h.update(chunk)
    return h.hexdigest()[:16]


def cache_path_for_image(input_path, cache_dir=None):
    """Where generate() stores/caches the depth map for input_path."""
    d = cache_dir or CACHE_DIR
    return os.path.join(d, f"depth_{cache_key_for_image(input_path)}.png")


def file_sha256(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def verify_model_file(path, size=None, sha256=None):
    """Return (ok, reason) for a downloaded/cached model file."""
    exp_size = MODEL_SIZE if size is None else size
    exp_sha = MODEL_SHA256 if sha256 is None else sha256
    try:
        actual_size = os.path.getsize(path)
    except OSError as e:
        return False, f"missing ({e})"
    if actual_size != exp_size:
        return False, f"size {actual_size} != expected {exp_size}"
    try:
        digest = file_sha256(path)
    except OSError as e:
        return False, f"unreadable ({e})"
    if digest.lower() != str(exp_sha).lower():
        return False, f"sha256 {digest[:16]}... != expected {str(exp_sha)[:16]}..."
    return True, "ok"


def _remove_quiet(path):
    try:
        os.remove(path)
    except OSError:
        pass


def ensure_model(cache_dir=None):
    model_path = (os.path.join(cache_dir, os.path.basename(MODEL_PATH))
                  if cache_dir else MODEL_PATH)
    os.makedirs(os.path.dirname(model_path) or ".", exist_ok=True)
    if os.path.exists(model_path):
        ok, reason = verify_model_file(model_path)
        if ok:
            return model_path
        print(f"Depth model {model_path} is invalid ({reason}); removing it and downloading again.",
              file=sys.stderr)
        _remove_quiet(model_path)
    print(f"Downloading Depth Anything V2 Small to {model_path} ...", file=sys.stderr)
    tmp = model_path + ".part"
    _remove_quiet(tmp)
    try:
        urllib.request.urlretrieve(MODEL_URL, tmp)
        ok, reason = verify_model_file(tmp)
        if not ok:
            raise RuntimeError(f"downloaded depth model failed validation ({reason})")
        os.replace(tmp, model_path)
    except Exception as e:
        _remove_quiet(tmp)
        if isinstance(e, RuntimeError) and "failed validation" in str(e):
            raise
        raise RuntimeError(f"depth model download failed: {e}") from e
    return model_path


def generate(input_path, cache_dir=None):
    cache_dir = cache_dir or CACHE_DIR
    os.makedirs(cache_dir, exist_ok=True)
    out_path = os.path.join(cache_dir, f"depth_{cache_key_for_image(input_path)}.png")
    if os.path.exists(out_path):
        return out_path

    # Imported lazily: offline / missing ONNX runtime is a non-fatal failure for
    # auto-depth (depth_image stays empty and effects degrade to no-op).
    import onnxruntime as ort

    model_path = ensure_model()

    img = Image.open(input_path).convert("RGB")
    orig_size = img.size

    # Depth Anything V2 requires input dimensions to be multiples of 14.
    # 518x518 is the recommended input size for the small model.
    input_size = (518, 518)
    resized = img.resize(input_size, Image.BILINEAR)
    arr = np.asarray(resized, dtype=np.float32) / 255.0

    # Standard ImageNet normalization (applied by the model's preprocessor).
    mean = np.array([0.485, 0.456, 0.406], dtype=np.float32)
    std = np.array([0.229, 0.224, 0.225], dtype=np.float32)
    arr = (arr - mean) / std
    tensor = np.transpose(arr, (2, 0, 1))[np.newaxis, ...]

    session = ort.InferenceSession(model_path, providers=["CPUExecutionProvider"])
    input_name = session.get_inputs()[0].name
    out = session.run(None, {input_name: tensor})[0]

    depth = np.squeeze(out).astype(np.float32)

    # 1. Percentile clipping: ignore extreme outliers (1% low/high) to stretch
    # the useful range.
    d_min, d_max = np.percentile(depth, 1), np.percentile(depth, 99)
    if d_max - d_min > 1e-6:
        depth = np.clip((depth - d_min) / (d_max - d_min), 0.0, 1.0)
    else:
        depth = np.zeros_like(depth)

    # 2. Store the smooth full-gradient map (the 10-step plateaus are
    # applied in the shader for parallax only; inflation uses this smooth map).
    depth_u8 = np.clip(np.floor(depth * 255.0 + 0.5), 0, 255).astype(np.uint8)
    depth_img = Image.fromarray(depth_u8, mode="L").resize(orig_size, Image.BILINEAR)
    depth_img.save(out_path, "PNG")
    return out_path


if __name__ == "__main__":
    if len(sys.argv) != 2:
        print("usage: depth_ai.py <image>", file=sys.stderr)
        sys.exit(1)
    try:
        print(generate(sys.argv[1]))
    except Exception as e:
        print(f"error: {e}", file=sys.stderr)
        sys.exit(1)
