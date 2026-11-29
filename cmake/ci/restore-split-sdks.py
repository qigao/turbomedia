"""Restore exact architecture-matched split SDK releases; never build upstream sources."""
import argparse
import hashlib
import importlib.util
import json
import os
from pathlib import Path
import subprocess
import tarfile

ROOT = Path(__file__).resolve().parents[2]
LOCK = json.loads((ROOT / "cmake/ci/sdk-lock.json").read_text(encoding="utf-8"))
parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("profile")
parser.add_argument("triplet")
scope = parser.add_mutually_exclusive_group()
scope.add_argument("--foundation-only", action="store_true",
                   help="Restore only Base and CMeta for the standalone native DSO gate")
scope.add_argument("--ace-codec-qualification", action="store_true",
                   help="Use the explicitly pinned published CNet 0.1.22 for the isolated ACE/codec gate")
scope.add_argument("--rtsp-qualification", action="store_true",
                   help="Restore Base/CMeta/Utils/CHttp and the explicit released CNet for native RTSP qualification")
args = parser.parse_args()
PROFILE, TRIPLET = args.profile, args.triplet
ISOLATED = args.foundation_only or args.ace_codec_qualification or args.rtsp_qualification
FIXED_PACKAGES = [p for p in LOCK["packages"]
                  if args.rtsp_qualification or not ISOLATED or p["repo"] in ("salts-base", "cmeta")]
RELEASE_PACKAGES = [] if ISOLATED else LOCK["release_packages"]
SELECTED = LOCK["profiles"][PROFILE]
if TRIPLET != SELECTED["triplet"]:
    raise ValueError("SDK profile/triplet mismatch")
INFRA = ROOT / "build/ci-infrastructure/vcpkg-cache"
SPEC = importlib.util.spec_from_file_location("cache_transport", INFRA / "scripts/setup-compiler-toolchain.py")
TRANSPORT = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(TRANSPORT)
INPUTS = ROOT / "build/ci-inputs"
INPUTS.mkdir(parents=True, exist_ok=True)
DEPS = ROOT / "build/dependencies"
DEPS.mkdir(parents=True, exist_ok=True)
VERSION_KEYS = {
    "salts-base": "SALTS_BASE_VERSION", "cmeta": "CMETA_VERSION",
    "salts-utils": "SALTS_UTILS_VERSION", "salts-cnet": "SALTS_CNET_VERSION",
    "chttp": "CHTTP_VERSION", "salts-netutils": "SALTSNET_VERSION",
}
env = {"VCPKG_CACHE_VERSION": LOCK["cache"], "VCPKG_TARGET_TRIPLET": TRIPLET}
restored = {}


def api(endpoint):
    return json.loads(subprocess.check_output(["gh", "api", endpoint], text=True, encoding="utf-8"))


def acquire(asset):
    target = INPUTS / asset["name"]
    TRANSPORT.verified_download(asset["url"], target, asset["sha256"], asset["size"])
    with target.open("rb") as stream:
        digest = hashlib.file_digest(stream, "sha256").hexdigest()
    if target.stat().st_size != asset["size"] or digest != asset["sha256"]:
        raise ValueError(f"SDK asset digest/size mismatch: {asset['name']}")
    return target


def asset_from_release(package, item):
    repo, version, name = package["repo"], package["version"], item["name"]
    url = f"https://github.com/qigao/{repo}/releases/download/v{version}/{name}"
    if Path(name).name != name or item["browser_download_url"] != url:
        raise ValueError(f"Noncanonical release asset: {repo}/{name}")
    return {"name": name, "url": url, "sha256": item["digest"].removeprefix("sha256:"), "size": item["size"]}


def install(package, asset, source, producer):
    repo = package["repo"]
    root = DEPS / f"{repo}-{package['version']}-{PROFILE}"
    root.mkdir()
    with tarfile.open(acquire(asset)) as archive:
        archive.extractall(root, filter="data")
    cmake = root / "lib/cmake" / package["pkg"] / f"{package['pkg']}Config.cmake"
    if not cmake.is_file():
        raise ValueError(f"Missing SDK config: {cmake}")
    env[package["root"]] = root.as_posix()
    env[VERSION_KEYS[repo]] = package["version"]
    restored[repo] = {"version": package["version"], "sha256": asset["sha256"], "commit": source}
    (root / "sdk-restore-receipt.json").write_text(
        json.dumps({**restored[repo], "profile": PROFILE, "producer": producer}, indent=2) + "\n",
        encoding="utf-8")
    return root


# These two release contracts are explicit prerequisites. Do not select older
# releases, unpublished source snapshots, or fake future SHA-256 values.
releases = {}
for package in RELEASE_PACKAGES:
    repo, version = package["repo"], package["version"]
    try:
        release = api(f"repos/qigao/{repo}/releases/tags/v{version}")
    except subprocess.CalledProcessError as error:
        raise RuntimeError(f"Required split SDK release unavailable: qigao/{repo} v{version}") from error
    if release["draft"] or release["prerelease"] or release["tag_name"] != f"v{version}":
        raise ValueError(f"Required stable release not available: {repo} {version}")
    if repo == "salts-cnet":
        pin = LOCK["ace_codec_qualification"]["package"]
        if (version != pin["version"] or release["id"] != pin["release_id"]
                or release["target_commitish"] != pin["source"]):
            raise ValueError("CNet release identity changed")
    releases[repo] = release

for package in FIXED_PACKAGES:
    acquire(package["manifest"])
    install(package, SELECTED["assets"][package["repo"]], package["source"], package["producer"])

if args.ace_codec_qualification or args.rtsp_qualification:
    qualification = LOCK["ace_codec_qualification"]
    package = qualification["package"]
    acquire(package["manifest"])
    install(package, qualification["assets"][PROFILE], package["source"], package["producer"])

for package in RELEASE_PACKAGES:
    repo, version = package["repo"], package["version"]
    assets = {item["name"]: item for item in releases[repo]["assets"]}
    manifest_asset = asset_from_release(package, assets[f"{repo}-{version}-manifest.json"])
    if repo == "salts-cnet" and manifest_asset != LOCK["ace_codec_qualification"]["package"]["manifest"]:
        raise ValueError("CNet manifest differs from the exact release lock")
    manifest = json.loads(acquire(manifest_asset).read_text(encoding="utf-8-sig"))
    if (manifest["repository"] != f"qigao/{repo}" or manifest["version"] != version
            or manifest["tag"] != f"v{version}"):
        raise ValueError(f"Release manifest identity mismatch: {repo}")
    if repo == "salts-cnet":
        pin = LOCK["ace_codec_qualification"]["package"]
        if manifest["commit"] != pin["source"] or str(manifest["ci"]["runId"]) != pin["producer"]:
            raise ValueError("CNet manifest differs from the locked producer")
    producer = api(f"repos/qigao/{repo}/actions/runs/{manifest['ci']['runId']}")
    if producer["conclusion"] != "success" or producer["head_sha"] != manifest["commit"]:
        raise ValueError(f"Release is not qualified at exact source: {repo}")
    profile = package.get("profile_map", {}).get(PROFILE, PROFILE)
    row, = (entry for entry in manifest["sdks"] if entry["profile"] == profile)
    asset = asset_from_release(package, assets[row["file"]])
    if asset["sha256"] != row["sha256"] or asset["size"] != row["sizeBytes"]:
        raise ValueError(f"Release manifest asset mismatch: {repo}")
    if repo == "salts-cnet":
        expected = LOCK["ace_codec_qualification"]["assets"][PROFILE]
        if asset != {key: expected[key] for key in ("name", "url", "sha256", "size")}:
            raise ValueError("CNet profile archive differs from the exact release lock")
    detail = row["sdk_manifest"]
    if detail["triplet"] != TRIPLET:
        raise ValueError(f"Release SDK triplet mismatch: {repo}")
    if repo == "salts-cnet":
        if (detail["base_version"] != restored["salts-base"]["version"]
                or detail["cache_version"] != LOCK["cache"]):
            raise ValueError("CNet uses a different Base/cache release")
        embedded_name = "salts-cnet-sdk-manifest.json"
    else:
        deps = detail["dependencies"]
        for name in ("salts-base", "cmeta", "salts-utils", "salts-cnet"):
            if deps["sdks"][name] != restored[name]:
                raise ValueError(f"SaltsNetUtils uses different {name} SDK bytes")
        if deps["vcpkg_cache"]["version"] != LOCK["cache"]:
            raise ValueError("SaltsNetUtils uses a different cache release")
        embedded_name = "saltsnet-sdk-manifest.json"
    root = install(package, asset, manifest["commit"], manifest["ci"]["runId"])
    if json.loads((root / embedded_name).read_text(encoding="utf-8-sig")) != detail:
        raise ValueError(f"Embedded SDK provenance mismatch: {repo}")

# The target SDK roots are never reused as host tools for Android.
if not ISOLATED and PROFILE.startswith("android-"):
    utils = next(p for p in LOCK["packages"] if p["repo"] == "salts-utils")
    host = LOCK["profiles"]["linux-clang-x64"]["assets"]["salts-utils"]
    host_root = DEPS / f"salts-utils-{utils['version']}-host-linux-x64"
    host_root.mkdir()
    with tarfile.open(acquire(host)) as archive:
        archive.extractall(host_root, filter="data")
    env["SALTS_UTILS_HOST_ROOT"] = host_root.as_posix()

with Path(os.environ["GITHUB_ENV"]).open("a", encoding="utf-8") as output:
    for key, value in env.items():
        output.write(f"{key}={value}\n")
roots = [value for key, value in env.items() if key.endswith("_ROOT") and key != "SALTS_UTILS_HOST_ROOT"]
if PROFILE.startswith("windows-"):
    with Path(os.environ["GITHUB_PATH"]).open("a", encoding="utf-8") as output:
        for root in roots:
            output.write(f"{root}/bin\n")
elif not PROFILE.startswith("android-"):
    var = "DYLD_LIBRARY_PATH" if PROFILE.startswith("macos-") else "LD_LIBRARY_PATH"
    with Path(os.environ["GITHUB_ENV"]).open("a", encoding="utf-8") as output:
        output.write(f"{var}={os.pathsep.join(root + '/lib' for root in roots)}\n")
print(f"Restored split SDK profile {PROFILE} at exact release identities")
