"""Check an application's exit status and diagnostic output for Slate tests."""

import argparse
import re
import subprocess
import sys


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--expect-failure", action="store_true")
    parser.add_argument("--reject")
    parser.add_argument("--require")
    parser.add_argument("command", nargs="+")
    args = parser.parse_args()
    result = subprocess.run(args.command, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    output = result.stdout.decode("utf-8", errors="replace")
    if args.reject and re.search(args.reject, output):
        sys.exit("Application emitted a value that must be redacted")
    if result.returncode < 0 or result.returncode >= 0xC0000000:
        sys.exit(f"Application terminated abnormally ({result.returncode})")
    if (result.returncode != 0) != args.expect_failure:
        sys.exit(f"Unexpected application exit status ({result.returncode})")
    if args.require and args.require not in output:
        sys.exit("Expected application diagnostic was missing")


if __name__ == "__main__":
    main()
