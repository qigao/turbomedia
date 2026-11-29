"""Restore the immutable vcpkg-cache media supplement, not a port build."""
import hashlib
import importlib.util
import json
import os
from pathlib import Path
import subprocess
import sys
import tarfile

ROOT = Path(__file__).resolve().parents[2]
LOCK = json.loads((ROOT / "cmake/ci/sdk-lock.json").read_text(encoding="utf-8"))["media"]
TRIPLET, HOST = sys.argv[1:]
INFRA = ROOT / "build/ci-infrastructure/vcpkg-cache"
SPEC = importlib.util.spec_from_file_location("cache_transport", INFRA / "scripts/setup-compiler-toolchain.py")
TRANSPORT = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(TRANSPORT)
INPUTS = ROOT / "build/ci-inputs/media-cache"
INPUTS.mkdir(parents=True)
REPO = LOCK["repository"]
TAG = LOCK["tag"]
RECIPE_PATHS = {"manifest": "vcpkg.json", "configuration": "vcpkg-configuration.json",
                "overlays": "vcpkg-overlays", "triplets": "vcpkg-triplets"}


def output(*args):
    return subprocess.check_output(args, text=True, encoding="utf-8").strip()


def api(endpoint):
    return json.loads(output("gh", "api", endpoint))


def download(name, expected=None):
    asset = assets[name]
    url = f"https://github.com/{REPO}/releases/download/{TAG}/{name}"
    if Path(name).name != name or asset["browser_download_url"] != url:
        raise ValueError(f"Noncanonical media release asset: {name}")
    size = asset["size"]
    sha = asset["digest"].removeprefix("sha256:")
    if {"size": size, "sha256": sha} != LOCK["assets"][name]:
        raise ValueError(f"Media asset differs from the exact release lock: {name}")
    if expected is not None and (size != expected["size"] or sha != expected["sha256"]):
        raise ValueError(f"Media asset metadata differs from the producer manifest: {name}")
    path = INPUTS / name
    TRANSPORT.verified_download(url, path, sha, size)
    with path.open("rb") as stream:
        digest = hashlib.file_digest(stream, "sha256").hexdigest()
    if path.stat().st_size != size or digest != sha:
        raise ValueError(f"Media release asset digest/size mismatch: {name}")
    return path


recipe = {key: output("git", "rev-parse", "HEAD:" + path) for key, path in RECIPE_PATHS.items()}
if recipe != LOCK["recipe"]:
    raise ValueError("Media port recipes changed; select a newly qualified immutable supplement")
if output("git", "-C", str(INFRA), "rev-parse", "HEAD") != LOCK["infrastructure_source"]:
    raise ValueError("Media infrastructure checkout differs from the pinned foundation release")
try:
    release = api(f"repos/{REPO}/releases/tags/{TAG}")
except subprocess.CalledProcessError as error:
    raise RuntimeError(f"Required media supplement unavailable: {REPO} {TAG}") from error
if (release["draft"] or release["prerelease"] or release["tag_name"] != TAG
        or release["id"] != LOCK["release_id"] or release["target_commitish"] != LOCK["source"]):
    raise ValueError("Expected the exact published stable media supplement")
assets = {item["name"]: item for item in release["assets"]}
if {name: {"sha256": item["digest"].removeprefix("sha256:"), "size": item["size"]}
        for name, item in assets.items()} != LOCK["assets"]:
    raise ValueError("Media release asset set differs from the exact release lock")
manifest = json.loads(download("media-cache-manifest.json").read_text(encoding="utf-8-sig"))
if (manifest["schema"] != 1 or manifest["repository"] != REPO or manifest["tag"] != TAG
        or manifest["recipe"] != recipe
        or manifest["infrastructure_source"] != LOCK["infrastructure_source"]
        or manifest["foundation_cache_version"] != LOCK["foundation_cache_version"]
        or manifest["source_sha"] != LOCK["source"]
        or manifest["product_source"] != LOCK["product_source"]
        or str(manifest["ci"]["runId"]) != LOCK["producer"]):
    raise ValueError("Media supplement was not produced from the selected infrastructure and recipes")
producer = api(f"repos/{REPO}/actions/runs/{manifest['ci']['runId']}")
if producer["head_sha"] != manifest["source_sha"] or producer["conclusion"] != "success":
    raise ValueError("Media supplement requires a successful exact-source producer workflow")
profiles = manifest["profiles"]
if len(profiles) != 7 or len({p["triplet"] for p in profiles}) != 7:
    raise ValueError("Media release lacks the complete seven-platform qualification")
row, = (p for p in profiles if p["triplet"] == TRIPLET and p["host_triplet"] == HOST)
index = json.loads(download(row["index"]["name"], row["index"]).read_text(encoding="utf-8-sig"))
if (index["recipe"] != recipe or index["triplet"] != TRIPLET or index["host_triplet"] != HOST
        or index["source_sha"] != manifest["source_sha"] or index["installed"] != row["installed"]
        or len(index["packages"]) != row["package_count"]):
    raise ValueError("Media profile index differs from the qualified release")
installed = row["installed"]
if installed["asset"] != f"installed-{TRIPLET}.tar.xz" or installed["payload"] != "vcpkg_installed":
    raise ValueError("Unexpected installed media closure name")
archive = download(installed["asset"], installed)
destination = ROOT / "build/dependencies/media-cache"
destination.mkdir()
with tarfile.open(archive, "r:xz") as payload:
    payload.extractall(destination, filter="data")
root = destination / installed["payload"]
if not (root / TRIPLET).is_dir() or not (root / HOST).is_dir():
    raise ValueError("Restored media closure lacks its selected target/host triplets")
with Path(os.environ["GITHUB_ENV"]).open("a", encoding="utf-8") as out:
    print(f"VCPKG_INSTALLED_DIR={root.as_posix()}", file=out)
    print(f"VCPKG_CACHE_REPOSITORY_ROOT={INFRA.as_posix()}", file=out)
if TRIPLET.startswith("qigao-"):
    with Path(os.environ["GITHUB_PATH"]).open("a", encoding="utf-8") as out:
        print((root / TRIPLET / "bin").as_posix(), file=out)
print(f"Restored {row['package_count']} exact media ABI packages: {TRIPLET}; no port build")
