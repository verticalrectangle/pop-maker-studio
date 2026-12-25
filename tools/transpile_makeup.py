#!/usr/bin/env python3
"""shaders/makeup (GLSL) → SPIR-V → Metal Shading Language.

Each <name>.vert / <name>.frag becomes <name>_vert.metal / <name>_frag.metal
with entry point mk_<name>_vert / mk_<name>_frag. Resource slots are fixed, the
same for every shader:

  buffer(0)            Frame  (makeup::FrameUniforms), both stages
  buffer(1)            Pass   (makeup::PassUniforms), fragment stage
  texture(n)/sampler(n) the GLSL binding minus 2, i.e. the order in which
                       src/makeup/gl_backend.cpp lists a program's samplers
  vertex attributes    stage_in: mesh.vert 0 position, 1 normal, 2 uv,
                       3 canonical position; flat.vert 0 clip, 1 data

Vertex buffers therefore start at a free index (2 or higher).

Usage: tools/transpile_makeup.py --out-dir <dir> [--glslang P] [--spirv-cross P]
                                 [--check]
  --check  compile only, write nothing (glslang is enough)
"""
import argparse
import os
import re
import subprocess
import sys
import tempfile

SRC = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "shaders", "makeup")


def run(cmd):
    r = subprocess.run(cmd, capture_output=True, text=True)
    if r.returncode:
        sys.exit(f"{' '.join(cmd[:1])} failed:\n{r.stdout}{r.stderr}")
    return r.stdout


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("--out-dir")
    ap.add_argument("--glslang", default="glslangValidator")
    ap.add_argument("--spirv-cross", default="spirv-cross")
    ap.add_argument("--check", action="store_true")
    args = ap.parse_args()
    if not args.check and not args.out_dir:
        ap.error("--out-dir or --check")
    common = open(os.path.join(SRC, "common.glsl")).read()
    names = sorted(f for f in os.listdir(SRC) if f.endswith((".vert", ".frag")))
    if args.out_dir:
        os.makedirs(args.out_dir, exist_ok=True)
    with tempfile.TemporaryDirectory() as td:
        for name in names:
            base, stage = name.split(".")
            src = os.path.join(td, name)
            body = open(os.path.join(SRC, name)).read()
            with open(src, "w") as f:
                f.write(f"#version 450\n{common}\n{body}")
            spv = os.path.join(td, name + ".spv")
            run([args.glslang, "-V", "-o", spv, src])
            if args.check:
                continue
            entry = f"mk_{base}_{stage}"
            cmd = [args.spirv_cross, spv, "--msl", "--msl-version", "20300", "--msl-ios",
                   "--rename-entry-point", "main", entry, stage, "--stage", stage,
                   "--output", os.path.join(args.out_dir, f"{base}_{stage}.metal")]
            # set, binding, buffer slot, texture slot, sampler slot
            for b in range(2):
                cmd += ["--msl-resource-binding", "0", str(b), str(b), "0", "0"]
            for m in re.finditer(r"^TEXTURE\((\d+)\)", body, re.M):
                b = int(m.group(1))
                cmd += ["--msl-resource-binding", "0", str(b), "0", str(b - 2), str(b - 2)]
            run(cmd)
    print(f"{len(names)} makeup shaders " + ("compile" if args.check else f"written to {args.out_dir}"))


if __name__ == "__main__":
    main()
