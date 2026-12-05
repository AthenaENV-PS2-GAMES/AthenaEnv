#!/usr/bin/env python3
"""Extract test results, timing distributions and native PC samples from validation logs."""

import argparse
import bisect
from collections import Counter
import json
import math
from pathlib import Path
import re
import statistics


def distribution(values):
    if not values:
        return None
    ordered = sorted(values)
    return {
        "count": len(ordered),
        "median": statistics.median(ordered),
        "p95": ordered[math.ceil(len(ordered) * 0.95) - 1],
        "max": ordered[-1],
    }


def symbol_table(path):
    symbols = []
    for line in path.read_text().splitlines():
        match = re.fullmatch(r"([0-9a-fA-F]+) [tT] (.+)", line.strip())
        if match:
            address, name = match.groups()
            symbols.append((int(address, 16), name))
    return sorted(symbols)


def parse_log(path, symbols):
    result = {
        "log": str(path), "tests": {}, "measurements": {}, "zone3Windows": [],
        "zone3Audio": [], "zone3Runtime": [], "zone3Tracks": [], "zone3Errors": [], "samples": {},
    }
    pc = Counter()
    active = False
    for line in path.read_text(errors="replace").splitlines():
        if "CF2_WARM lv11 " in line:
            active = True
            result["zone3Warm"] = line.split("CF2_WARM ", 1)[1]
        if "CF2_VIEW prof" in line:
            active = False
        if active and "CF2_PERF " in line:
            result["zone3Windows"].append(json.loads(line.split("CF2_PERF ", 1)[1]))
        if active and "CF2_AUDIO {" in line:
            result["zone3Audio"].append(json.loads(line.split("CF2_AUDIO ", 1)[1]))
        if active and "CF2_RUNTIME " in line:
            result["zone3Runtime"].append(json.loads(line.split("CF2_RUNTIME ", 1)[1]))
        if "CF2_TRACK " in line:
            track, _, measurements = line.split("CF2_TRACK ", 1)[1].partition(" ")
            result["zone3Tracks"].append({"path": track, **fields(measurements)})
        if "CF2_SUMMARY " in line:
            result["zone3Summary"] = json.loads(line.split("CF2_SUMMARY ", 1)[1])
        if "CF2_TICK_HIST " in line:
            histogram = json.loads(line.split("CF2_TICK_HIST ", 1)[1])
            result["zone3TickHistogramMs"] = histogram
            values = [ms for ms, count in enumerate(histogram) for _ in range(count)]
            result["zone3TickTimingMs"] = distribution(values)
        if "CF2_DONE" in line:
            result["zone3Completed"] = True
        error = re.search(r"CF2_(?:FATAL|SCRIPT_ERROR|PAGEFAIL|IMGFAIL)\b.*", line)
        if error:
            result["zone3Errors"].append(error.group(0))
        match = re.search(r"ATHENA_(?:IMPROVEMENTS|BASELINE) (.+)", line)
        if not match:
            continue
        kind, _, rest = match.group(1).partition(" ")
        if kind.startswith("COMPLETE_"):
            result["outcome"] = kind
        if kind == "PC":
            pc[int(rest.split()[0], 16)] += 1
        if kind in ("DISC", "FPU", "FIRST_PLAY", "FLIP", "HEAP", "PAGE_TIMING", "RPC", "SAMPLER", "SAMPLER_FRAME", "STREAM"):
            result["measurements"].setdefault(kind, []).append(fields(rest))
        if kind in ("PASS", "FAIL"):
            name, _, payload = rest.partition(" ")
            if rest.startswith("{"):
                data = json.loads(rest)
                name = data["name"]
            elif payload.startswith("{"):
                data = json.loads(payload)
            else:
                data = payload
            result["tests"][name] = {"outcome": kind, "data": data}
            if isinstance(data, dict) and isinstance(data.get("values"), list):
                result["tests"][name]["timingMs"] = distribution(data["values"])
            if isinstance(data, dict) and isinstance(data.get("frameMs"), list):
                result["tests"][name]["timingMs"] = distribution(data["frameMs"])
            if name == "present" and isinstance(data, dict):
                result["tests"][name]["timingMs"] = {
                    mode: distribution(values) for mode, values in data.items()
                }

    if result["zone3Windows"]:
        result["zone3DistributionOfWindows"] = {
            field: distribution([sample[field] for sample in result["zone3Windows"]])
            for field in ("tickMs", "renderMs", "flipMs", "fps", "tps")
        }
    addresses = [entry[0] for entry in symbols]
    for address, count in pc.items():
        index = bisect.bisect_right(addresses, address) - 1
        name = f"{address:08x}"
        if index >= 0:
            base, symbol = symbols[index]
            name = f"{symbol}+0x{address - base:x}"
        result["samples"][name] = count
    return result


def fields(text):
    values = {}
    for key, value in re.findall(r"(\w+)=(\S+)", text):
        if re.fullmatch(r"[+-]?\d+", value):
            value = int(value)
        elif re.fullmatch(r"[+-]?\d+\.\d+", value):
            value = float(value)
        values[key] = value
    return values


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("logs", type=Path, nargs="+")
    parser.add_argument("--symbols", type=Path, help="output of EE nm -n on the native ELF")
    parser.add_argument("--check", action="store_true", help="fail unless each log completed successfully")
    args = parser.parse_args()
    symbols = symbol_table(args.symbols) if args.symbols else []
    results = [parse_log(path, symbols) for path in args.logs]
    print(json.dumps(results, indent=2))
    return int(args.check and any(
        (result.get("outcome") != "COMPLETE_PASS" and not result.get("zone3Completed"))
        or result["zone3Errors"]
        or any(test["outcome"] == "FAIL" for test in result["tests"].values())
        for result in results
    ))


if __name__ == "__main__":
    raise SystemExit(main())
