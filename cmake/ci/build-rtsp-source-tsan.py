"""Build the exact first-party RTSP SDK dependency graph from source under TSan.

This is a scoped runtime instrumentation build, not a release producer or a
consumer/install validation test. No first-party binary SDK fallback.
"""
import json
import os
from pathlib import Path
import subprocess

ROOT = Path(__file__).resolve().parents[2]
LOCK = json.loads((ROOT / "cmake/ci/sdk-lock.json").read_text(encoding="utf-8"))["rtsp_source_tsan"]
SOURCE = ROOT / "build/rtsp-tsan-source"
BUILD = ROOT / "build/rtsp-tsan-upstream"
EVIDENCE = ROOT / "build/rtsp-tsan-evidence"
EVIDENCE.mkdir(parents=True)
FLAGS = "-O1 -g -fsanitize=thread -fno-omit-frame-pointer"
FOUNDATION = Path(os.environ["FOUNDATION_ROOT"])
TRIPLET = os.environ["VCPKG_TARGET_TRIPLET"]
ENV = os.environ.copy()
ENV["VCPKG_CONFIGURATION_SUBDIR"] = ""
ENV["VCPKG_INSTALLED_DIR"] = FOUNDATION.as_posix()
ENV["VCPKG_CACHE_REPOSITORY_ROOT"] = (ROOT / "build/ci-infrastructure/vcpkg-cache").as_posix()
ENV["LD_LIBRARY_PATH"] = str(FOUNDATION / TRIPLET / "lib")
VERSIONS = {"salts-base": "SALTS_BASE_VERSION", "salts-cnet": "SALTS_CNET_VERSION",
            "cmeta": "CMETA_VERSION", "salts-utils": "SALTS_UTILS_VERSION",
            "chttp": "CHTTP_VERSION"}

def run(*args):
    subprocess.run([str(x) for x in args], env=ENV, check=True)

def output(*args):
    return subprocess.check_output([str(x) for x in args], env=ENV, text=True).strip()

receipts = []
for package in LOCK["packages"]:
    name, version, source = package["repo"], package["version"], package["source"]
    src = SOURCE / name
    if output("git", "-C", src, "rev-parse", "HEAD") != source:
        raise ValueError(f"Incorrect TSan source: {name}")
    binary = BUILD / name
    stage = BUILD / (name + "-sdk")
    if name == "salts-base":
        # Actual pinned Unicode input download used by upstream source CI.
        data = src / "build/unicode-data/17.0.0"
        run("cmake", f"-DSALTS_UNICODE_DATA_DIR={data}", "-P", src / "unicode/data/Download.cmake")
    run("cmake", "-S", src, "-B", binary, "-G", "Ninja",
        "-DCMAKE_BUILD_TYPE=Debug", "-DCMAKE_C_COMPILER=clang", "-DCMAKE_CXX_COMPILER=clang++",
        "-DCMAKE_C_COMPILER_LAUNCHER=ccache", "-DCMAKE_CXX_COMPILER_LAUNCHER=ccache",
        f"-DCMAKE_C_FLAGS={FLAGS}", f"-DCMAKE_CXX_FLAGS={FLAGS}",
        "-DCMAKE_EXE_LINKER_FLAGS=-fsanitize=thread",
        "-DCMAKE_SHARED_LINKER_FLAGS=-fsanitize=thread",
        "-DCMAKE_MODULE_LINKER_FLAGS=-fsanitize=thread",
        "-DCMAKE_EXPORT_COMPILE_COMMANDS=ON", "-DBUILD_TESTS=OFF",
        f"-DCMAKE_INSTALL_PREFIX={stage}", "-DCMAKE_INSTALL_LIBDIR=lib",
        f"-DVCPKG_INSTALLED_DIR={FOUNDATION}", f"-DVCPKG_TARGET_TRIPLET={TRIPLET}",
        f"-DCMAKE_PREFIX_PATH={FOUNDATION / TRIPLET}")
    run("cmake", "--build", binary, "--parallel", "4")
    run("cmake", "--install", binary)
    commands = json.loads((binary / "compile_commands.json").read_text(encoding="utf-8"))
    native = [entry for entry in commands if Path(entry["file"]).suffix.lower() in (".c", ".cc", ".cpp", ".cxx")]
    if not native or any("-fsanitize=thread" not in entry.get("command", " ".join(entry.get("arguments", [])))
                         for entry in native):
        raise ValueError(f"Incomplete source instrumentation: {name}")
    ENV[package["root"]] = str(stage)
    ENV[VERSIONS[name]] = version
    ENV["LD_LIBRARY_PATH"] = str(stage / "lib") + os.pathsep + ENV["LD_LIBRARY_PATH"]
    receipts.append({"repository": "qigao/" + name, "source": source, "version": version,
                     "instrumented_units": len(native), "root": str(stage)})
    (EVIDENCE / "sources.json").write_text(json.dumps(receipts, indent=2) + "\n", encoding="utf-8")

# Only the actual source-produced SDK paths are supplied to the product.
with Path(os.environ["GITHUB_ENV"]).open("a", encoding="utf-8") as target:
    for package in LOCK["packages"]:
        for key in (package["root"], VERSIONS[package["repo"]]):
            print(f"{key}={ENV[key]}", file=target)
    print(f"LD_LIBRARY_PATH={ENV['LD_LIBRARY_PATH']}", file=target)
print("Built all five exact first-party SDK sources with TSan.")
