#!/usr/bin/env python3
"""Install a product or foundation manifest with the shared vcpkg toolchain."""
import argparse
import os
from pathlib import Path
import subprocess


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--manifest-root", type=Path, default=Path.cwd())
    parser.add_argument("--install-root", type=Path, required=True)
    parser.add_argument("--triplet", required=True)
    parser.add_argument("--host-triplet", required=True)
    args = parser.parse_args(argv)
    for key in ("VCPKG_ROOT", "VCPKG_CACHE_REPOSITORY_ROOT"):
        if not os.environ.get(key):
            parser.error(f"{key} is required")
    manifest = args.manifest_root.resolve()
    vcpkg = Path(os.environ["VCPKG_ROOT"]) / ("vcpkg.exe" if os.name == "nt" else "vcpkg")
    # Keep the product overlays in vcpkg-configuration.json ahead of the
    # shared ports and triplets selected by the infrastructure checkout.
    shared = Path(os.environ["VCPKG_CACHE_REPOSITORY_ROOT"]).resolve()
    env = dict(os.environ, VCPKG_OVERLAY_PORTS=str(shared / "ports"),
               VCPKG_OVERLAY_TRIPLETS=str(shared / "triplets"))
    return subprocess.run([
        str(vcpkg.resolve()), "install",
        f"--x-manifest-root={manifest}",
        f"--x-install-root={args.install_root.resolve()}",
        f"--triplet={args.triplet}", f"--host-triplet={args.host_triplet}",
    ], cwd=manifest, env=env).returncode


if __name__ == "__main__":
    raise SystemExit(main())
