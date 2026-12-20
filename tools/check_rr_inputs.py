"""Check Persona 3 Reload's live NGX inputs against independent calculations on the same frame.
Run a -Developer build with DevDumps=1, trigger dev/dump.txt, then pass the dev/frames directory.
Only the active view inside each texture is checked. Requires numpy.
"""
from __future__ import annotations

import argparse
import json
from pathlib import Path

import numpy as np


def require(condition, problem):
    if not condition:
        raise ValueError(problem)


def matrices(info):
    w, h = info["render"]
    jitter = np.asarray(info["jitter"])
    require(np.max(np.abs(jitter)) <= 1, "jitter outside a render pixel")
    require(np.isfinite(info["frame_ms"]) and info["frame_ms"] > 0, "invalid frame interval")
    require(0 < info["pre_exposure"] < np.inf, "invalid pre-exposure")
    require(32 <= info["taa_params"][1] <= 127, "effective jitter count")
    require(np.allclose(jitter, info["taa_params"][2:], atol=0.00006), "TAA jitter mismatch")

    def read(key):
        result = np.array(info[key]).reshape(4, 4)
        require(np.all(np.isfinite(result)), f"non-finite matrix {key}")
        return result

    view = read("world_to_view")
    proj = read("view_to_clip")
    require(np.allclose(view[:3, :3] @ view[:3, :3].T, np.eye(3), atol=2e-5), "camera rotation")
    require(np.allclose(view[:, 3], [0, 0, 0, 1], atol=1e-5), "view needs affine coordinates")
    require(proj[0, 0] > 0 and proj[1, 1] > 0 and proj[3, 2] > 0, "reverse-Z projection")
    require(abs(np.linalg.det(proj)) > 1e-8, "singular projection")
    shift = np.eye(4)
    shift[3, :2] = jitter * [2 / w, -2 / h]
    # Reproject points with the jitter applied just once. Include camera translation in this comparison.
    actual = view @ proj @ shift
    game = read("world_to_clip")
    require(np.allclose(actual[:3], game[:3], atol=1e-5) and
            np.allclose(actual[3], game[3], atol=0.002), "projection misses or duplicates jitter/translation")
    return view, proj, read("clip_to_prev_clip")


def brdf(f0, alpha, cosine):
    """NVIDIA RR appendix, EnvBRDFApprox2. Expand the matrix products independently of the shader."""
    t = np.abs(cosine)
    t2, t3, a, a3 = t*t, t*t*t, alpha, alpha**3
    bias = ((0.99044 - 1.28514*t) + a*(1.29678 - 0.755907*t)) / (
        (1 + 2.92338*t + 59.4188*t3) + a*(20.3225 - 27.0302*t + 222.592*t3)
        + a3*(121.563 + 626.13*t + 316.627*t3))
    scale = ((0.0365463 + 3.32707*t) + a*(9.0632 - 9.04756*t)) / (
        (1 + 3.59685*t2 - 1.36772*t3) + a*(9.04401 - 16.3174*t2 + 9.22949*t3)
        + a3*(5.56589 + 19.7886*t2 - 20.2123*t3))
    bias *= np.clip(f0[..., 1]*50, 0, 1)
    return np.maximum(0, scale)[..., None]*f0 + np.maximum(0, bias)[..., None]


def check(path, info):
    require(info["rr"] == 1, "RR disabled")
    w, h = info["render"]
    iw, ih = info["input"]
    ow, oh = info["output"]
    require(0 < w <= min(iw, ow) and 0 < h <= min(ih, oh), "invalid render size")
    view, proj, prev = matrices(info)
    frame = info["frame"]

    def texture(key, dtype, channels=1, size=None):
        tw, th = size or (iw, ih)
        filename = path / f"{frame:06}_{key}_{tw}x{th}.bin"
        require(filename.stat().st_size == tw*th*channels*np.dtype(dtype).itemsize, f"bad size for {key}")
        shape = (th, tw, channels) if channels > 1 else (th, tw)
        return np.memmap(filename, dtype=dtype, mode="r", shape=shape)[:h, :w]

    depth = texture("rrdepth", "<f4")
    g_a = texture("rra", "<u4")
    def material(key):
        size = (path / f"{frame:06}_{key}_{iw}x{ih}.bin").stat().st_size
        return texture(key, "<f2" if size == iw*ih*8 else "u1", 4)

    g_b = material("rrb")
    g_c = material("rrc")
    vel = texture("rrvelocity", "<u2", 4)
    motion = texture("rrmotion", "<f2", 2, (w, h))
    guides = [texture("rr" + key, "<f2", 4, (w, h)) for key in ("diffuse", "specular", "normals")]
    color = texture("color", "<f2", 4, (w, h))
    worst = np.zeros(6)
    n_lit = n_velocity = 0
    gamma = np.arange(256, dtype=np.float32)/255
    linear = np.where(gamma <= .04045, gamma/12.92, ((gamma+.055)/1.055)**2.4)
    x = np.arange(w, dtype=np.float32)[None, :]
    for start in range(0, h, 128):
        band = slice(start, min(h, start+128))
        y = np.arange(start, band.stop, dtype=np.float32)[:, None]
        z = depth[band]
        require(np.all((z >= 0) & (z <= 1)), "non-hardware depth")
        require(np.all(np.isfinite(color[band, :, :3])), "invalid scene color")
        diffuse, spec, nr = (g[band].astype(np.float32) for g in guides)
        b = g_b[band]
        flags = np.rint(b[..., 3].astype(np.float32)*255).astype(np.int32) if b.dtype.kind == 'f' else b[..., 3]
        lit = (z > 0) & ((flags & 15) != 0)
        n_lit += int(lit.sum())
        # R10G10B10A2 world normals and two BGRA8 textures, the latter sRGB.
        packed = g_a[band]
        norm = np.stack([(packed >> i) & 1023 for i in (0, 10, 20)], axis=-1).astype(np.float32) / 511.5 - 1
        norm /= np.linalg.norm(norm, axis=-1, keepdims=True)
        norm[~lit] = 0
        if b.dtype.kind == "f":
            metal, specular, rough = (b[..., i].astype(np.float32) for i in range(3))
        else:
            rough, specular, metal = (b[..., i].astype(np.float32)/255 for i in range(3))
        rough[~lit] = 0
        base = g_c[band, :, :3].astype(np.float32) if g_c.dtype.kind == "f" else linear[g_c[band, :, 2::-1]]
        diff = base * (1-metal[..., None])
        diff[~lit] = .5
        # An sRGB texture fetch decodes to a GPU-specific approximation. Test in source code units.
        # Comparing in linear light alone over-penalizes the bright end of an 8-bit ramp.
        def encode(values):
            return 255*np.where(values <= .0031308, values*12.92, 1.055*np.maximum(values, 0)**(1/2.4)-.055)

        code_error = np.max(np.abs(encode(diffuse[..., :3])-encode(diff)))
        f0 = base * metal[..., None] + (0.08*specular*(1-metal))[..., None]
        sx, sy = (2*x+1)/w-1, 1-(2*y+1)/h
        vx, vy = sx/proj[0, 0], sy/proj[1, 1]
        nv = norm @ view[:3, :3].astype(np.float32)
        cosine = -(nv[..., 0]*vx + nv[..., 1]*vy + nv[..., 2])/np.sqrt(1+vx*vx+vy*vy)
        expected_spec = brdf(f0, rough*rough, cosine)
        expected_spec[~lit] = 0
        # NDC previous position minus current, scaled to render pixels. Camera-only pixels use reprojection.
        p = prev.astype(np.float32)
        pw = sx*p[0, 3]+sy*p[1, 3]+z*p[2, 3]+p[3, 3]
        encoded = vel[band, :, :2]
        moving = encoded[..., 0] > 0
        n_velocity += int(moving.sum())
        max_motion = 0
        for axis, coord, scale in [(0, sx, w/2), (1, sy, -h/2)]:
            pos = sx*p[0, axis] + sy*p[1, axis] + z*p[2, axis] + p[3, axis]
            encoded_delta = (32767.0-encoded[..., axis].astype(np.float32))/(65535*.499*.5)
            delta = np.where(moving, encoded_delta, pos / pw - coord)*scale
            # Allow binary16 rounding at large displacement and <0.003 px arithmetic differences.
            err = np.abs(motion[band, :, axis].astype(np.float32)-delta)/(1+np.abs(delta))
            max_motion = np.maximum(max_motion, err.max())
        worst = np.maximum(worst, [np.max(np.abs(diffuse[..., :3]-diff)),
                                   np.max(np.abs(spec[..., :3]-expected_spec)),
                                   np.max(np.abs(nr[..., :3]-norm)), np.max(np.abs(nr[..., 3]-rough)),
                                   max_motion, code_error])
    require(n_lit > 0, "no lit surfaces in this capture")
    print(f"{frame} {w}x{h} {g_b.dtype}/{g_c.dtype} lit={n_lit} velocity={n_velocity} phases={info['taa_params'][1]} "
          f"max errors (diffuse, specular, normal, roughness, normalized MV, sRGB codes) {worst.round(6)}")
    # Half an sRGB source step plus rounding to binary16. Enforce the linear bound too.
    require(np.all(worst < [.005, .005, .001, .001, .003, .54]), "guide or motion mismatch")
    return w*h


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("directory", type=Path)
    args = parser.parse_args()
    rows = [json.loads(row) for row in (args.directory / "frames.jsonl").read_text().splitlines() if row.strip()]
    require(len({r["frame"] for r in rows}) == len(rows) > 0, "empty dump or repeated frame IDs")
    pixels = sum(check(args.directory, row) for row in rows)
    print(f"Passed {len(rows)} frames, {pixels} input pixels")


if __name__ == "__main__":
    main()
