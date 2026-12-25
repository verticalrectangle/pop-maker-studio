#!/usr/bin/env python3
"""Do the OpenGL and Metal makeup backends draw the same picture?

Renders the same frames of recorded captures with makeup-replay here and with
arkit-native-replay on a Mac, then compares them pixel by pixel. The Mac draws
the faces measured here, so only decode, masks, geometry and passes can differ;
--measure lets each side find the eyelids and lips itself, which adds what two
CPUs make of the same landmark model. Build both from the same sources.

  tools/makeup_parity.py <out dir> --ssh "ssh user@mac" --mac-dir <engine repo there>
      [--build build] [--fixtures ~/arkit_fixtures] [--captures a,b] [--looks a,b]
      [--frames-per-capture 8] [--amount 1] [--overlay] [--measure]

The Mac needs the captures in ~/arkit_fixtures and build-mac/arkit-native-replay
(scripts/build_mac.sh). Differences are in 8-bit levels, the largest channel of
each pixel. Every pair must stay within
  mean  %(mean)s    p99.9  %(p999)s    pixels over %(big)s  %(share)s
Writes <out>/parity.json and, for the worst pair of each look,
<look>_worst.png: OpenGL, Metal, difference x16. Exit code 1 on a failure.
Needs numpy and Pillow. The images show a real face: keep them private.
"""
import argparse
import json
import os
import re
import shlex
import subprocess
import sys

import numpy as np
from PIL import Image

LIMITS = {"mean": 0.2, "p999": 3.0, "big": 16, "share": 1e-5}


def run(cmd):
    r = subprocess.run(cmd, capture_output=True, text=True)
    if r.returncode:
        sys.exit(f"{shlex.join(cmd)}\n{r.stdout}{r.stderr}")
    return r.stdout


def spread(frames, n):
    """n frames over the capture, first and last picks included."""
    if len(frames) <= n:
        return frames
    return sorted({frames[round(i * (len(frames) - 1) / (n - 1))] for i in range(n)})


def difference(a, b):
    return np.abs(a.astype(np.int16) - b.astype(np.int16)).max(axis=2)


def measure(d):
    return {"mean": float(d.mean()), "p999": float(np.percentile(d, 99.9)), "max": int(d.max()),
            "share": float((d > LIMITS["big"]).mean())}


def load(path):
    return np.asarray(Image.open(path).convert("RGB"))


def main():
    doc = __doc__ % {k: v for k, v in LIMITS.items()}
    ap = argparse.ArgumentParser(description=doc, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("out")
    ap.add_argument("--ssh", required=True)
    ap.add_argument("--mac-dir", required=True)
    ap.add_argument("--build", default="build")
    ap.add_argument("--fixtures", default=os.path.expanduser("~/arkit_fixtures"))
    ap.add_argument("--captures")
    ap.add_argument("--looks")
    ap.add_argument("--frames-per-capture", type=int, default=8)
    ap.add_argument("--amount", type=float, default=1.0)
    ap.add_argument("--overlay", action="store_true")
    ap.add_argument("--measure", action="store_true")
    args = ap.parse_args()

    root = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..")
    looks = args.looks.split(",") if args.looks else sorted(
        f[:-5] for f in os.listdir(os.path.join(root, "models/face/arkit")) if f.endswith(".json"))
    captures = args.captures.split(",") if args.captures else sorted(
        d for d in os.listdir(args.fixtures) if d.startswith("arkit_"))
    replay = os.path.join(args.build, "makeup-replay")
    ssh = shlex.split(args.ssh)
    host, transport = ssh[-1], shlex.join(ssh[:-1])
    options = ["--amount", str(args.amount)] + (["--overlay"] if args.overlay else [])

    results, worst = [], {}
    for cap in captures:
        src = os.path.join(args.fixtures, cap)
        gl, mtl = os.path.join(args.out, "gl", cap), os.path.join(args.out, "metal", cap)
        # Frames whose image is on disk, spread over the capture.
        have = sorted(int(m.group(1)) for m in (re.fullmatch(r"f(\d+)\.jpg", f) for f in os.listdir(src)) if m)
        frames = ",".join(map(str, spread(have[10:], args.frames_per_capture)))
        faces = os.path.join(args.out, cap + ".faces")
        os.makedirs(args.out, exist_ok=True)
        run([replay, src, gl, ",".join(looks), "--frames", frames, "--raw", "--faces", faces] + options)
        there = f"/tmp/makeup-parity/{cap}"
        run(ssh + [f"rm -rf {there} && mkdir -p {there}"])
        run(["rsync", "-a", "-e", transport, faces, f"{host}:{there}/faces"])
        os.remove(faces)
        print(run(ssh + [f"cd {args.mac_dir} && build-mac/arkit-native-replay "
                         f"~/arkit_fixtures/{cap} {there} {','.join(looks)} --frames {frames} --raw --time "
                         + shlex.join(options + ([] if args.measure else ["--faces", there + "/faces"]))]).strip())
        os.makedirs(mtl, exist_ok=True)
        run(["rsync", "-a", "--delete", "--exclude", "faces", "-e", transport, f"{host}:{there}/", mtl + "/"])
        run(ssh + [f"rm -rf {there}"])
        for frame in map(int, frames.split(",")):
            for look in ["raw"] + looks:
                name = f"f{frame:04d}" + ("" if len(looks) == 1 and look != "raw" else f"_{look}") + ".png"
                a, b = load(os.path.join(gl, name)), load(os.path.join(mtl, name))
                d = difference(a, b)
                m = measure(d)
                results.append({"capture": cap, "frame": frame, "look": look, **m})
                if look not in worst or m["mean"] > worst[look][0]:
                    worst[look] = (m["mean"], a, b, d)

    for look, (_, a, b, d) in worst.items():
        big = np.repeat(np.clip(d * 16, 0, 255).astype(np.uint8)[:, :, None], 3, axis=2)
        Image.fromarray(np.concatenate([a, b, big], axis=1)).save(os.path.join(args.out, f"{look}_worst.png"))
    with open(os.path.join(args.out, "parity.json"), "w") as f:
        json.dump(results, f, indent=1)

    print(f"{'look':<14}{'pairs':>6}{'mean':>8}{'p99.9':>8}{'max':>6}{'> ' + str(LIMITS['big']):>10}   (worst pair)")
    failed = 0
    for look in ["raw"] + looks:
        rows = [r for r in results if r["look"] == look]
        top = {k: max(r[k] for r in rows) for k in ("mean", "p999", "max", "share")}
        ok = look == "raw" or all(top[k] <= LIMITS[k] for k in ("mean", "p999", "share"))
        failed += not ok
        print(f"{look:<14}{len(rows):>6}{top['mean']:>8.3f}{top['p999']:>8.1f}{top['max']:>6}{top['share']:>10.2e}"
              + ("" if ok else "   FAIL"))
    print("raw is the JPEG decoders' own difference." + ("" if failed else " Parity: PASS"))
    sys.exit(1 if failed else 0)


if __name__ == "__main__":
    main()
