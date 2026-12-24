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
MODEL_URL = "https://huggingface.co/onnx-community/depth-anything-v2-small/resolve/main/onnx/model_quantized.onnx"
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


def ensure_model():
    os.makedirs(CACHE_DIR, exist_ok=True)
    if os.path.exists(MODEL_PATH) and os.path.getsize(MODEL_PATH) > 1_000_000:
        return MODEL_PATH
    print(f"Downloading Depth Anything V2 Small to {MODEL_PATH} ...", file=sys.stderr)
    tmp = MODEL_PATH + ".part"
    urllib.request.urlretrieve(MODEL_URL, tmp)
    os.replace(tmp, MODEL_PATH)
    return MODEL_PATH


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
