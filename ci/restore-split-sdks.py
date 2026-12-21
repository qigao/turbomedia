"""Restore the selected release archives and verify their producer-owned Slate packages."""
import argparse
import hashlib
import importlib.util
import json
import os
from pathlib import Path
import subprocess
import tarfile
import tempfile


ROOT = Path(__file__).resolve().parents[1]
LOCK = json.loads((ROOT / "ci/sdk-lock.json").read_text(encoding="utf-8"))
INPUTS = ROOT / "build/ci-inputs"
DEPS = ROOT / "build/dependencies"
INFRA = Path(os.environ["VCPKG_CACHE_REPOSITORY_ROOT"]).resolve()
SPEC = importlib.util.spec_from_file_location("cache_transport", INFRA / "scripts/setup-compiler-toolchain.py")
TRANSPORT = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(TRANSPORT)


def acquire(repo, pin, name, digest, size):
    if Path(name).name != name:
        raise ValueError(f"Invalid {repo} asset name")
    # A replacement release may reuse both the version and the asset name.
    dest = INPUTS / str(pin["release_id"]) / name
    dest.parent.mkdir(parents=True, exist_ok=True)
    url = f"https://github.com/qigao/{repo}/releases/download/v{pin['version']}/{name}"
    TRANSPORT.verified_download(url, dest, digest, size)
    with dest.open("rb") as stream:
        if dest.stat().st_size != size or hashlib.file_digest(stream, "sha256").hexdigest() != digest:
            raise ValueError(f"Invalid size or SHA-256 for {name}")
    return dest


def read_release(repo, pin):
    release = json.loads(subprocess.check_output(
        ["gh", "api", f"repos/qigao/{repo}/releases/{pin['release_id']}"], encoding="utf-8"))
    if release["draft"] or release["prerelease"] or release["tag_name"] != "v" + pin["version"]:
        raise ValueError(f"Unexpected release identity for {repo}")
    meta = pin["manifest"]
    assets = {a["name"]: a for a in release["assets"]}
    def download(name, digest, size):
        entry = assets[name]
        if entry["digest"] != "sha256:" + digest or entry["size"] != size:
            raise ValueError(f"Published asset differs from the pinned manifest: {name}")
        return acquire(repo, pin, name, digest, size)
    path = download(meta["name"], meta["sha256"], meta["size"])
    data = json.loads(path.read_text(encoding="utf-8-sig"))
    if data["version"] != pin["version"] or data["commit"] != pin["source"]:
        raise ValueError(f"Incorrect manifest identity for {repo}")
    return data, download


def restore(repo, pin, profile, triplet, receipts):
    manifest, download = read_release(repo, pin)
    producer_profile = profile
    if repo == "salts-cnet":
        producer_profile = profile.replace("windows-llvm-mingw-", "windows-").replace("linux-clang-", "linux-").replace("macos-clang-", "macos-")
    row, = [r for r in manifest["sdks"] if r.get("profile", r.get("platform")) == producer_profile]
    detail = row.get("sdk_manifest", {})
    if row.get("triplet", detail.get("triplet", triplet)) != triplet:
        raise ValueError(f"{repo} SDK triplet mismatch for {profile}")
    if repo == "chttp":
        for field, name in (("base", "salts-base"), ("cmeta", "cmeta"),
                            ("utils", "salts-utils"), ("cnet", "salts-cnet")):
            dep = detail[field]
            if receipts[name] != {"version": dep["version"], "sha256": dep["sha256"],
                                  "commit": dep["source"]}:
                raise ValueError(f"CHttp requires a different {name} SDK for {profile}")
    if repo == "salts-netutils":
        mismatches = []
        for name, required in detail["dependencies"]["sdks"].items():
            selected = receipts.get(name)
            if selected != required:
                actual = selected["version"] if selected else "absent"
                mismatches.append(f"{name} requires {required['version']} (selected {actual})")
        if mismatches:
            raise ValueError(f"{repo} {pin['version']} needs a matching upstream SDK: " + ", ".join(mismatches))
    if "base_version" in detail and detail["base_version"] != receipts["salts-base"]["version"]:
        raise ValueError(f"{repo} requires SaltsBase {detail['base_version']}")
    name = row["file"]
    archive = download(name, row["sha256"], row["sizeBytes"])
    dest = DEPS / f"{repo}-{pin['version']}-{pin['release_id']}-{profile}"
    with tempfile.TemporaryDirectory(dir=DEPS) as tmp:
        stage = Path(tmp) / "sdk"
        stage.mkdir()
        with tarfile.open(archive) as tar:
            tar.extractall(stage, filter="data")
        pkg_path = Path("share/slate") / pin["target"] / "pkg.json"
        pkg = json.loads((stage / pkg_path).read_text(encoding="utf-8-sig"))
        if pkg["name"] != pin["target"] or pkg["version"] != pin["version"]:
            raise ValueError(f"Incorrect Slate package identity: {repo}/{pkg_path}")
        if not dest.exists():
            stage.rename(dest)
        else:
            # Reuse only an identical verified install, including its runtime files.
            files = {f.relative_to(stage) for f in stage.rglob("*") if f.is_file()}
            if files != {f.relative_to(dest) for f in dest.rglob("*") if f.is_file()}:
                raise ValueError(f"Restored SDK file set differs from the pinned archive: {dest}")
            for relative in files:
                with (stage / relative).open("rb") as left, (dest / relative).open("rb") as right:
                    if hashlib.file_digest(left, "sha256").digest() != hashlib.file_digest(right, "sha256").digest():
                        raise ValueError(f"Restored SDK differs from the pinned archive: {dest / relative}")
    return dest, {"version": pin["version"], "sha256": row["sha256"], "commit": pin["source"]}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("profile", choices=LOCK["profiles"])
    parser.add_argument("triplet")
    scope = parser.add_mutually_exclusive_group()
    scope.add_argument("--foundation-only", action="store_true")
    scope.add_argument("--ace-codec-qualification", action="store_true")
    scope.add_argument("--rtsp-qualification", action="store_true")
    args = parser.parse_args()
    if LOCK["profiles"][args.profile] != args.triplet:
        parser.error("profile/triplet mismatch")
    INPUTS.mkdir(parents=True, exist_ok=True)
    DEPS.mkdir(parents=True, exist_ok=True)
    env = {"VCPKG_TARGET_TRIPLET": args.triplet}
    receipts = {}
    roots = []
    stop_after = ("cmeta" if args.foundation_only else "salts-cnet" if args.ace_codec_qualification
                  else "chttp" if args.rtsp_qualification else "salts-netutils")
    for repo, pin in LOCK["packages"].items():
        root, receipts[repo] = restore(repo, pin, args.profile, args.triplet, receipts)
        env[pin["env"] + "_ROOT"] = root.as_posix()
        env[pin["env"] + "_VERSION"] = pin["version"]
        roots.append(root)
        if repo == stop_after:
            break
    if args.profile.startswith("windows-"):
        with Path(os.environ["GITHUB_PATH"]).open("a", encoding="utf-8") as out:
            for root in roots:
                print((root / "bin").as_posix(), file=out)
    elif args.profile.startswith("linux-"):
        # Native ld must resolve indirect dependencies of the RTC and
        # signaling shared libraries before Slate stages the runtime files.
        paths = [(root / "lib").as_posix() for root in roots]
        if os.environ.get("LD_LIBRARY_PATH"):
            paths.append(os.environ["LD_LIBRARY_PATH"])
        env["LD_LIBRARY_PATH"] = os.pathsep.join(paths)
    with Path(os.environ["GITHUB_ENV"]).open("a", encoding="utf-8") as out:
        for key, value in env.items():
            print(f"{key}={value}", file=out)
    print(f"Verified {len(roots)} published Slate SDKs for {args.profile}")


if __name__ == "__main__":
    main()
