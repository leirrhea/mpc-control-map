#!/usr/bin/env python3
"""Build the Control Map test console's virtual MIDI daemon (armv7 + arm64) with Zig.

  python build_vmidi.py
"""
import os
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
TARGETS = (("arm-linux-gnueabihf.2.31", "armv7"), ("aarch64-linux-gnu.2.31", "arm64"))
CFLAGS = ["-std=gnu11", "-Wall", "-Wextra", "-Werror"]


def zig(args):
    cmd = [sys.executable, "-m", "ziglang"] + args
    print(" ".join(cmd))
    subprocess.run(cmd, check=True, cwd=HERE)


def main():
    for target, sub in TARGETS:
        out = os.path.join(HERE, sub, "vmidi")
        os.makedirs(os.path.dirname(out), exist_ok=True)
        # Debug build on purpose: Zig's armv7 release builds of this minimal
        # dlopen/seq program crashed at load on MPC OS 3.11; Debug runs clean.
        zig(["build-exe", "-target", target, "-O", "Debug", "-fstrip", "-lc", "-lpthread", "-cflags"] + CFLAGS +
            ["--", os.path.join(HERE, "vmidi.c"), "-femit-bin=" + out])
        print("built", out, os.path.getsize(out), "bytes")


if __name__ == "__main__":
    main()
