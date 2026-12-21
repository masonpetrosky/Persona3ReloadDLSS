"""Check material-aware AO at Paulownia Mall with a developer frame dump (see docs/plan.md).

A shell sample has a raster-matched, front-facing triangle and a distinct segment of
the same instance facing it within 10 cm. This is evidence about geometry, not a
material ID. This test scene needs both characters and static surroundings.
"""
from __future__ import annotations

import argparse
import json
from pathlib import Path

import numpy as np

from check_rr_inputs import require


def read_maps(root, row):
    w, h = row["render"]
    iw, ih = row["input"]
    require(0 < w <= iw and 0 < h <= ih, "invalid active area")

    def tex(key, dtype, channels=1):
        path = root / f"{row['frame']:06}_{key}_{iw}x{ih}.bin"
        n = path.stat().st_size
        if dtype is None:  # GBufferB is BGRA8, or RGBA16F in RenoDX's native path.
            dtype = "u1" if n == iw * ih * channels else "<f2"
        require(n == iw * ih * channels * np.dtype(dtype).itemsize, f"bad size for {key}")
        shape = (ih, iw) if channels == 1 else (ih, iw, channels)
        return np.memmap(path, mode="r", dtype=dtype, shape=shape)[:h, :w]

    raw, fixed, restored = (tex(k, "<f2") for k in ("aomask", "aofixed", "aorestored"))
    flags = tex("gbufferb", None, 4)[..., 3]
    shell = tex("aoshell", "<f4", 2)
    return raw, fixed, restored, flags, shell


def check_mesh_visibility(instances, visibility, materials, area):
    """Catch a single broken layer even when a much larger working mesh hides it in the mean."""
    # Keep similar geometry coverage across 4K, Quality and Performance. Ignore tiny slivers.
    minimum = max(100, round(500 * area / (3840 * 2160)))
    ids, counts = np.unique(instances, return_counts=True)
    visible = ids[counts > minimum]
    require(len(visible) >= 2, "need multiple visible meshes")
    for index in visible:
        values = visibility[instances == index]
        mean, zeros = values.mean(), (values == 0).mean()
        evidence = f"mesh {index} n={values.size} visibility={mean:.4f} zero={zeros:.1%}"
        if materials:
            require(0.20 < mean < 0.98 and zeros < 0.75, f"AO missing or collapsed on {evidence}")
        else:
            require(mean < 0.15 and zeros > 0.80, f"opaque control failed on {evidence}")
    return len(visible)


def check(root, row, control=False):
    raw, fixed, restored, flags, shell = read_maps(root, row)
    require(row["aofix_ran"] and row["rr"], "expected active AO and RR")
    require(row["ao_materials"] in (0, 1), "missing material mode")
    require(control or row["ao_materials"] == 1, "AO is not checking materials")
    share = row["aochars"]
    require(0 < share <= 0.5, "test with a nonzero AO share up to 0.5")
    require(len(row["ao_restored"]) == 3 and row["ao_restored"][2] == 0, "missed AO restoration")
    require(np.isfinite(raw).all() and np.isfinite(fixed).all(), "nonfinite AO")
    require(np.array_equal(raw.view("<u2"), restored.view("<u2")), "AO changed after restore")
    if flags.dtype != np.uint8:
        flags = np.rint(flags.astype(np.float32)*255).astype(np.uint8)
    vis = np.clip(raw.astype(np.float32), 0, 1)
    expected = np.where(flags & 0x40, vis, 1 - share * (1 - vis))
    require(np.max(np.abs(expected - fixed)) < 0.0006, "AO share or preserved pixels mismatch")

    bits = shell[..., 1].view("<u4")
    gap = shell[..., 0]
    surface, outer = (bits >> 12) & 63, (bits >> 18) & 63
    front, same = (bits & (1 << 24)) != 0, (bits & (1 << 25)) != 0
    paired = (flags == 129) & front & same & (gap > 0) & (surface != outer)
    require(paired.sum() >= 1000, "too little paired geometry in this view")
    instances = bits[paired] & 4095
    meshes = check_mesh_visibility(instances, vis[paired], row["ao_materials"], vis.size)
    exposed = (flags == 193) & (gap == 0) & ((bits & 4095) > 0)
    require(exposed.sum() >= 1000, "no static control")
    mean, zeros = vis[paired].mean(), (vis[paired] == 0).mean()
    baseline = vis[exposed].mean()
    print(f"{row['frame']} {row['render']} materials={row['ao_materials']} meshes={meshes} paired={instances.size} "
          f"visibility={mean:.4f} zero={zeros:.1%} static={baseline:.4f} restored={vis.size}")
    require(0.55 < baseline < 0.99, "static AO absent or implausible")
    if row["ao_materials"]:
        require(0.25 < mean < 0.9 and zeros < 0.70, "AO collapsed or missing under layers")
    else:
        require(mean < 0.10 and zeros > 0.85, "opaque control did not reproduce the defect")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("directory", type=Path)
    parser.add_argument("--with-control", action="store_true", help="also require an opaque control frame")
    args = parser.parse_args()
    rows = [json.loads(line) for line in (args.directory / "frames.jsonl").read_text().splitlines() if line.strip()]
    require(len({r["frame"] for r in rows}) == len(rows) > 0, "no frames or duplicate frame ID")
    for row in rows:
        check(args.directory, row, args.with_control)
    require({row["ao_materials"] for row in rows} == ({0, 1} if args.with_control else {1}), "incomplete comparison")


if __name__ == "__main__":
    main()
