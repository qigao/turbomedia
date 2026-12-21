"""Stage an Android or iOS SDK for each requested architecture."""
import os
from pathlib import Path
import platform
import subprocess
import sys


ROOT = Path(__file__).resolve().parents[2]
ANDROID = {"arm64-v8a": "android-arm64", "x86_64": "android-x64", "x86": "android-x86"}
IOS = {"arm64": ("ios-arm64", "iphoneos"), "x86_64": ("ios-x64-simulator", "iphonesimulator")}


def target_environment(target):
    env = os.environ.copy()
    directory = env.get("TURBOMEDIA_SDK_ENVS")
    if directory:
        # One CI restore output (KEY=value) per target, so a multi-ABI build
        # selects matching libraries as well as the correct compiler.
        source = Path(directory) / (target + ".env")
        for line in source.read_text(encoding="utf-8-sig").splitlines():
            if not line.strip() or line.lstrip().startswith("#"):
                continue
            key, sep, value = line.partition("=")
            if not sep or not key.isidentifier():
                raise SystemExit(f"Invalid environment entry in {source}")
            env[key] = value
    return env


def android_toolchain(env):
    if env.get("NDK_LLVM_ROOT"):
        return
    ndk = env.get("ANDROID_NDK") or env.get("ANDROID_NDK_HOME") or env.get("ANDROID_NDK_LATEST_HOME")
    if not ndk:
        raise SystemExit("Set ANDROID_NDK or NDK_LLVM_ROOT to the installed Android NDK.")
    host = {"Windows": "windows", "Linux": "linux", "Darwin": "darwin"}[platform.system()]
    env["NDK_LLVM_ROOT"] = str(Path(ndk) / "toolchains" / "llvm" / "prebuilt" / (host + "-x86_64"))


def stage(target, prefix, env):
    preset = env.get("BUILD_TYPE", "Release").lower()
    if not env.get("MEDIA_SLATE_ROOT"):
        media_prefix = ROOT / "out" / "media-packages" / target / preset
        subprocess.run(["slate", "install", "--root", str(ROOT / "slates"), "--preset", preset,
                        "--platform", target, "--components", "runtime,dev", "--prefix", str(media_prefix)],
                       env=env, check=True)
        env["MEDIA_SLATE_ROOT"] = str(media_prefix)
    subprocess.run(["slate", "install", "--root", str(ROOT), "--preset", preset,
                    "--platform", target, "--components", "runtime,dev", "--prefix", str(prefix)],
                   env=env, check=True)


def main(system):
    if system == "android":
        for abi in os.environ.get("ABIS", "arm64-v8a x86_64 x86").split():
            if abi not in ANDROID:
                raise SystemExit(f"Unsupported Android ABI: {abi}")
            target = ANDROID[abi]
            env = target_environment(target)
            android_toolchain(env)
            stage(target, Path("install", abi).resolve(), env)
    elif system == "ios":
        libraries = []
        for arch in os.environ.get("ARCHS", "arm64 x86_64").split():
            if arch not in IOS:
                raise SystemExit(f"Unsupported iOS architecture: {arch}")
            target, sdk = IOS[arch]
            env = target_environment(target)
            env["IOS_SDKROOT"] = subprocess.check_output(
                ["xcrun", "--sdk", sdk, "--show-sdk-path"], text=True, env=env).strip()
            prefix = Path("install", arch).resolve()
            stage(target, prefix, env)
            libraries.extend(["-library", str(prefix / "lib/libturbo_media_ios.a"),
                              "-headers", str(prefix / "include")])
        subprocess.run(["xcodebuild", "-create-xcframework", *libraries,
                        "-output", "TurboMedia.xcframework"], check=True)
    else:
        raise SystemExit("Usage: build_sdk.py android|ios")


if __name__ == "__main__":
    main(*sys.argv[1:])
