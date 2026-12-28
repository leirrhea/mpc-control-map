#!/usr/bin/env python3
"""Package the Control Map launcher app into dist/control-map-<version>.zip."""
import hashlib
import os
import sys
import zipfile

HERE = os.path.dirname(os.path.abspath(__file__))
APP = os.path.join(HERE, "app")
DIST = os.path.join(HERE, "dist")
VERSION = sys.argv[1] if len(sys.argv) > 1 else "0.2.1"

FILES = [
    ("install.sh", "install.sh"),
    ("uninstall.sh", "uninstall.sh"),
    ("launcher.json", "launcher.json"),
    ("button.png", "button.png"),
    ("run.sh", "run.sh"),
]
DIRS = ["fonts", "armv7", "arm64"]


def main():
    os.makedirs(DIST, exist_ok=True)
    out = os.path.join(DIST, "control-map-%s.zip" % VERSION)
    with zipfile.ZipFile(out, "w", zipfile.ZIP_DEFLATED) as z:
        for src, dst in FILES:
            p = os.path.join(APP, src)
            if not os.path.exists(p):
                raise SystemExit("missing " + p)
            zi = zipfile.ZipInfo("control-map/" + dst)
            zi.external_attr = (0o755 if dst.endswith(".sh") else 0o644) << 16
            with open(p, "rb") as f:
                z.writestr(zi, f.read())
        for d in DIRS:
            dp = os.path.join(APP, d)
            for name in sorted(os.listdir(dp)):
                p = os.path.join(dp, name)
                if not os.path.isfile(p):
                    continue
                arc = "control-map/%s/%s" % (d, name)
                zi = zipfile.ZipInfo(arc)
                mode = 0o755 if (d.startswith("arm") or name.endswith(".sh")) else 0o644
                zi.external_attr = mode << 16
                with open(p, "rb") as f:
                    z.writestr(zi, f.read())
    sha = hashlib.sha256(open(out, "rb").read()).hexdigest()
    print("built", out, os.path.getsize(out), "bytes")
    print("sha256", sha)


if __name__ == "__main__":
    main()
