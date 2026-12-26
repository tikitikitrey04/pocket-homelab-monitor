#!/usr/bin/env python3
"""Test the firmware parser, HTTP reader and freshness model with ASan/UBSan."""
from pathlib import Path
import subprocess

root = Path(__file__).resolve().parents[1]
headers = [p for p in (root / ".esphome/build/pocket-monitor").rglob("ArduinoJson.h")
           if (p.parent / "ArduinoJson").is_dir()]
if not headers:
    retained = root / ".esphome/tests/arduinojson-src/ArduinoJson.h"
    if retained.is_file():
        headers = [retained]
    else:
        raise SystemExit("Compile firmware once to fetch ESPHome's pinned ArduinoJson headers.")
out = root / ".esphome/tests"
out.mkdir(parents=True, exist_ok=True)
flags = [
    "clang++", "-std=c++17", "-Wall", "-Wextra", "-Werror", "-Wpedantic",
    "-fsanitize=address,undefined", "-fno-omit-frame-pointer", "-g",
    "-I", str(root / "includes"), "-I", str(headers[0].parent),
]
binary = out / "kuma-parser-tests"
subprocess.run(flags + [str(root / "tests/kuma_parser_test.cpp"), "-o", str(binary)], check=True)
args = [str(binary), str(root / "tests/fixtures")]
samples = root / ".esphome/kuma-samples"
if (samples / "metadata.json").is_file() and (samples / "heartbeat.json").is_file():
    args += [str(samples / "metadata.json"), str(samples / "heartbeat.json")]
subprocess.run(args, check=True)
reader_binary = out / "kuma-reader-tests"
subprocess.run(flags + [str(root / "tests/kuma_reader_test.cpp"), "-o", str(reader_binary)], check=True)
subprocess.run([str(reader_binary)], check=True)
freshness_binary = out / "kuma-freshness-tests"
subprocess.run(flags + [str(root / "tests/kuma_freshness_test.cpp"), "-o", str(freshness_binary)], check=True)
subprocess.run([str(freshness_binary), str(root / "tests/fixtures")], check=True)
