#!/usr/bin/env python3
"""Build the MPC Control Map launcher app (armv7) and the touch test helper with Zig.

  python build_app.py            both
  python build_app.py app        only cm-page
  python build_app.py touch      only cm_touch
"""
import os
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
APP = os.path.join(HERE, "app")
TARGET = "arm-linux-gnueabihf.2.31"
TARGET64 = "aarch64-linux-gnu.2.31"
CFLAGS = ["-std=gnu11", "-Wall", "-Wextra", "-Werror", "-I" + os.path.join(APP, "src")]


def zig(args):
    cmd = [sys.executable, "-m", "ziglang"] + args
    print(" ".join(cmd))
    subprocess.run(cmd, check=True, cwd=HERE)


def build_app():
    for target, sub in ((TARGET, "armv7"), (TARGET64, "arm64")):
        out = os.path.join(APP, sub, "cm-page")
        os.makedirs(os.path.dirname(out), exist_ok=True)
        zig(["build-exe", "-target", target, "-O", "ReleaseSafe", "-fstrip", "-lc", "-lm", "-lpthread",
             "-cflags"] + CFLAGS +
            ["--", os.path.join(APP, "src", "cm_page.c"), "-femit-bin=" + out])
        print("built", out, os.path.getsize(out), "bytes")


def build_touch():
    out = os.path.join(APP, "tools", "cm_touch")
    zig(["build-exe", "-target", TARGET, "-O", "ReleaseSmall", "-fstrip", "-lc",
         os.path.join(APP, "tools", "cm_touch.c"), "-femit-bin=" + out])
    print("built", out, os.path.getsize(out), "bytes")


if __name__ == "__main__":
    what = sys.argv[1:] or ["app", "touch"]
    for w in what:
        if w == "app":
            build_app()
        elif w == "touch":
            build_touch()
        else:
            raise SystemExit("unknown target " + w)
