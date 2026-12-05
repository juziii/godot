#!/usr/bin/env python3
"""Compare readbacks; requires numpy and Pillow. Inputs have linear tonemapping, sRGB output."""
import argparse
from pathlib import Path

import numpy as np
from PIL import Image


def load(directory):
    files = sorted(Path(directory).glob("frame-*.png"))
    assert files, directory
    rgb = np.stack([np.asarray(Image.open(x).convert("RGB"), dtype=np.float32) / 255.0 for x in files])
    linear = np.where(rgb <= 0.04045, rgb / 12.92, ((rgb + 0.055) / 1.055) ** 2.4)
    return rgb, linear


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("exact")
    parser.add_argument("sampled")
    parser.add_argument("--single", action="store_true")
    parser.add_argument("--preview", type=Path)
    args = parser.parse_args()
    exact_rgb, exact = load(args.exact)
    sampled_rgb, sampled = load(args.sampled)
    if args.single:
        assert np.array_equal(exact_rgb[0], sampled_rgb[0]), "One-light fallback changed the image"
        print("one-light exact fallback: pixel-identical")
        return
    assert len(sampled) > 1 and np.any(sampled[0] != sampled[1]), "The stochastic path never changed a pixel"
    assert np.max(np.abs(exact[0] - exact[-1])) <= 1e-6, "The reference should be static without TAA"
    region = np.s_[20:-22, 28:-28, :]
    target = exact.mean(axis=0)[region]
    mean = sampled.mean(axis=0)[region]
    mean_luma_ratio = float(mean.mean() / target.mean())
    single_mae = float(np.abs(sampled[0][region] - target).mean())
    average_mae = float(np.abs(mean - target).mean())
    print(f"linear ROI energy ratio={mean_luma_ratio:.4f}, single MAE={single_mae:.5f}, mean MAE={average_mae:.5f}")
    assert 0.85 < mean_luma_ratio < 1.15, "Unexpected energy shift"
    assert average_mae < single_mae * 0.6, "The sampled estimator did not converge"
    if args.preview:
        frame_mean = sampled.mean(axis=0)
        srgb = np.where(frame_mean <= 0.0031308, frame_mean * 12.92, 1.055 * frame_mean ** (1.0 / 2.4) - 0.055)
        strips = np.concatenate((exact_rgb[0], sampled_rgb[0], srgb), axis=1)
        Image.fromarray(np.uint8(np.clip(strips * 255.0 + 0.5, 0, 255))).save(args.preview)


if __name__ == "__main__":
    main()
