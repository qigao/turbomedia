"""Run Slate's native suite and preserve its output and result for CI."""
from pathlib import Path
import re
import subprocess
import sys
import time
import xml.etree.ElementTree as ET


def main(args):
    output = Path("build")
    output.mkdir(exist_ok=True)
    suite = ET.Element("testsuite", name="TurboMedia")
    current = None
    failures = 0
    with (output / "slate-tests.log").open("w", encoding="utf-8") as log:
        with subprocess.Popen(["slate", "test", *args], stdout=subprocess.PIPE,
                              stderr=subprocess.STDOUT, text=True, encoding="utf-8",
                              errors="replace") as process:
            for line in process.stdout:
                print(line, end="", flush=True)
                log.write(line)
                match = re.fullmatch(r"(RUN|PASS|FAIL)\s+(\S+)(?:\s+(.*))?", line.strip())
                if not match:
                    continue
                event, name, detail = match.groups()
                if event == "RUN":
                    current = ET.SubElement(suite, "testcase", name=name)
                    started = time.monotonic()
                elif current is not None and current.get("name") == name:
                    current.set("time", f"{time.monotonic() - started:.3f}")
                    if event == "FAIL":
                        ET.SubElement(current, "failure", message=detail or "Slate reported failure")
                        failures += 1
                    current = None
            status = process.wait()
    if current is not None or not len(suite) or (status and not failures):
        if current is None:
            current = ET.SubElement(suite, "testcase", name="Slate test runner")
        ET.SubElement(current, "failure", message=f"Suite incomplete (exit {status}). See slate-tests.log")
        failures += 1
    suite.set("tests", str(len(suite)))
    suite.set("failures", str(failures))
    ET.ElementTree(suite).write(output / "test-results.xml", encoding="utf-8", xml_declaration=True)
    return status or int(bool(failures))


if __name__ == "__main__":
    sys.stdout.reconfigure(encoding="utf-8")
    sys.exit(main(sys.argv[1:]))
