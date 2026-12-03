"""Build the exact first-party RTSP SDK dependency graph from source under TSan.

This is a scoped runtime instrumentation build, not a release producer or a
consumer/install validation test. No first-party binary SDK fallback.
"""
import json
import os
from pathlib import Path
import subprocess

ROOT = Path(__file__).resolve().parents[1]
LOCK = json.loads((ROOT / "ci/sdk-lock.json").read_text(encoding="utf-8"))["packages"]
SOURCE = ROOT / "build/rtsp-tsan-source"
BUILD = ROOT / "build/rtsp-tsan-upstream"
EVIDENCE = ROOT / "build/rtsp-tsan-evidence"
EVIDENCE.mkdir(parents=True, exist_ok=True)
FOUNDATION = Path(os.environ["FOUNDATION_ROOT"])
ENV = os.environ.copy()
ENV["VCPKG_CONFIGURATION_SUBDIR"] = ""
ENV["VCPKG_INSTALLED_DIR"] = FOUNDATION.as_posix()
ENV["VCPKG_CACHE_REPOSITORY_ROOT"] = (ROOT / "build/ci-infrastructure/vcpkg-cache").as_posix()
ENV["SALTS_BUILD_POSIX_VCPKG_INSTALLED_DIR"] = str(FOUNDATION)
ENV["SALTS_BUILD_PIPEWIRE_INCLUDE_DIR"] = "/usr/include/pipewire-0.3"
ENV["SALTS_BUILD_SPA_INCLUDE_DIR"] = "/usr/include/spa-0.2"
ENV["SALTS_BUILD_RE2C_ROOT"] = ENV["RE2C_ROOT"]
ENV["SALTS_BUILD_LEMON_ROOT"] = ENV["LEMON_ROOT"]
# The utils producer addresses the complete tool package, including tools/<RID>.
ENV["SLATE_RE2C_ROOT"] = str(Path(ENV["RE2C_ROOT"]).parents[1])
ENV["SLATE_LEMON_ROOT"] = str(Path(ENV["LEMON_ROOT"]).parents[1])
ENV["SALTS_BASE_SOURCE_ROOT"] = str(SOURCE / "salts-base")

# Install the upstream SDK targets used by this RTSP source qualification.
TARGETS = {
    "salts-base": ("salts", "native_io", "asn1", "simd", "uri_parser",
                   "datetime_parser", "cserde", "json_parser", "json_cserde_adapter",
                   "query_vm", "toml_parser", "tinytest", "binary_parser", "cyaml",
                   "csv_parser", "cyaml_json_adapter", "salts_parser_regex",
                   "xml_parser", "unicode", "media", "cmd_parser", "dotenv_parser"),
    "salts-cnet": ("salts_crypto", "cnet"),
    "cmeta": ("cmeta_cmeta", "cmeta_cstl", "cmeta_plugin_abi", "cmeta_provider",
              "cmeta_plugin", "cmeta_ace", "cmeta_cflow"),
    "salts-utils": ("data_bind", "data_bind_plugin", "jinja"),
    "chttp": ("chttp_server", "chttp_client", "chttp_app"),
}

def run(*args):
    subprocess.run([str(x) for x in args], env=ENV, check=True)

def output(*args):
    return subprocess.check_output([str(x) for x in args], env=ENV, text=True).strip()

receipts = []
for name, targets in TARGETS.items():
    package = LOCK[name]
    version, source = package["version"], package["source"]
    src = SOURCE / name
    if output("git", "-C", src, "rev-parse", "HEAD") != source:
        raise ValueError(f"Incorrect TSan source: {name}")
    binary = BUILD / name
    stage = BUILD / (name + "-sdk")
    slate = ENV["TM_SALTS_BASE_SLATE"] if name == "salts-base" else "slate"
    if name == "salts-base":
        ENV["SALTS_UNICODE_DATA_DIR"] = str(BUILD / "unicode-data/17.0.0")
        run(slate, "exec", "--root", src, "unicode-sync")
    run(slate, "install", "--root", src, "--platform", "linux-x64", "--preset", "tsan",
        "--build-dir", binary, "--components", "runtime,dev", "--prefix", stage, "--targets", *targets)
    for target in targets:
        pkg = json.loads((stage / "share/slate" / target / "pkg.json").read_text(encoding="utf-8"))
        if pkg["name"] != target or pkg["version"] != version:
            raise ValueError(f"Incorrect source-built package: {name}/{target}")
    commands = json.loads((binary / "compile_commands.json").read_text(encoding="utf-8"))
    native = [entry for entry in commands if Path(entry["file"]).suffix.lower() in (".c", ".cc", ".cpp", ".cxx")]
    if not native or any("-fsanitize=thread" not in entry.get("command", " ".join(entry.get("arguments", [])))
                         for entry in native):
        raise ValueError(f"Incomplete source instrumentation: {name}")
    ENV[package["env"] + "_ROOT"] = str(stage)
    ENV[package["env"] + "_VERSION"] = version
    if name == "salts-cnet":
        ENV["SALTSCORE_ROOT"] = str(stage)
    receipts.append({"repository": "qigao/" + name, "source": source, "version": version,
                     "instrumented_units": len(native), "root": str(stage)})
    (EVIDENCE / "sources.json").write_text(json.dumps(receipts, indent=2) + "\n", encoding="utf-8")

# Only the actual source-produced SDK paths are supplied to the product.
with Path(os.environ["GITHUB_ENV"]).open("a", encoding="utf-8") as target:
    for name in TARGETS:
        for suffix in ("_ROOT", "_VERSION"):
            key = LOCK[name]["env"] + suffix
            print(f"{key}={ENV[key]}", file=target)
print("Built all five exact first-party SDK sources with TSan.")
