#!/usr/bin/env python3
"""Compare Lua 5.4 and native self-transpilation, excluding C++ compilation."""

import argparse
import json
from pathlib import Path
import re
import statistics
import subprocess
import tempfile
import time


ROOT = Path(__file__).resolve().parents[1]
# Start and end labels printed by src/translator.lua and src/luax.lua.
STAGES = {
    "Tokenizing": "tokenize",
    "Generating AST for": "parse",
    "Generating C++ code for": "cpp",
    "Generating hpp code for": "hpp",
    "Formatting C++ Code for": "format_cpp",
    "Formatting hpp Code for": "format_hpp",
    "Writing transpiled output for": "write",
}
EVENT = re.compile(r"(.+?) (src/\S+\.lua) at (\S+)\.\.\.$")


def stage_times(log, raw, modules):
    starts = {}
    elapsed = {}
    last_parse = first_cpp = None
    for line in log.splitlines():
        event = EVENT.fullmatch(line)
        if not event:
            continue
        label, source, stamp = event.groups()
        label = label.replace("Done writing and done transpiling", "Done Writing transpiled output for")
        stage = STAGES.get(label.removeprefix("Done "))
        if stage is None:
            continue
        key = (source, stage)
        if label == "Done Generating AST for":
            last_parse = float(stamp)
        elif stage == "cpp" and first_cpp is None:
            first_cpp = float(stamp)
        if label.startswith("Done "):
            elapsed[key] = (float(stamp) - starts.pop(key)) * 1000
        else:
            starts[key] = float(stamp)
    # Includes dependency scanning for the last file and the coroutine capability check.
    totals = {"parse_to_cpp": (first_cpp - last_parse) * 1000}
    for stage in STAGES.values():
        if raw and stage.startswith("format"):
            continue
        values = [ms for (_, name), ms in elapsed.items() if name == stage]
        if len(values) != modules:
            raise RuntimeError(f"Expected {modules} timings for {stage}, found {len(values)}")
        totals[stage] = sum(values)
    return totals


def run_once(command, raw, work, reference):
    with tempfile.TemporaryDirectory(dir=work) as temp:
        build = Path(temp)
        args = command + ["-t", "src/luax.lua", "-b", temp, "-o", str(work / "luax")]
        if raw:
            args.append("-r")
        # Flush the completion message before either runtime tears down its state.
        args = ["stdbuf", "-oL"] + args
        rss = work / "rss"
        if Path("/usr/bin/time").is_file() and Path("/proc").is_dir():
            args = ["/usr/bin/time", "-f", "%M", "-o", str(rss)] + args
        start = time.perf_counter()
        lines = []
        complete = None
        with subprocess.Popen(args, cwd=ROOT, stdout=subprocess.PIPE, text=True) as process:
            for line in process.stdout:
                if line.startswith("Transpilation complete."):
                    complete = time.perf_counter()
                lines.append(line)
            status = process.wait()
        end = time.perf_counter()
        if status or complete is None:
            raise RuntimeError(f"Self-transpilation failed (exit {status}): {''.join(lines)}")
        log = "".join(lines)
        files = {p.name: p.read_bytes() for p in build.iterdir() if p.is_file()}
        if "Up to date:" in log or "luax.cpp" not in files:
            raise RuntimeError("Incomplete or cached self-transpilation")
        if files != reference.setdefault(raw, files):
            raise RuntimeError(f"Generated output differs from first run (raw={raw})")
        modules = sum(name.endswith(".cpp") for name in files)
        result = {
            "wall_ms": (end - start) * 1000,
            "to_message_ms": (complete - start) * 1000,
            "exit_ms": (end - complete) * 1000,
            "cpu_ms": stage_times(log, raw, modules),
        }
        if rss.exists():
            result["max_rss_kib"] = int(rss.read_text())
        return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--lua", default="lua5.4")
    parser.add_argument("--luax", type=Path, default=ROOT / "build/luax")
    parser.add_argument("--runs", type=int, default=16)
    parser.add_argument("--warmups", type=int, default=2)
    args = parser.parse_args()
    if args.runs < 1 or args.warmups < 0:
        parser.error("Use at least one measured run and nonnegative warm-ups")
    commands = {"lua": [args.lua, "src/luax.lua"], "native": [str(args.luax.resolve())]}
    samples = {}
    reference = {}
    with tempfile.TemporaryDirectory(prefix="luax-profile-") as directory:
        for i in range(-args.warmups, args.runs):
            # Balance which engine and which format runs first.
            for raw in (bool(i % 2), not bool(i % 2)):
                mode = "raw" if raw else "formatted"
                for engine in (reversed(commands) if i % 4 >= 2 else commands):
                    sample = run_once(commands[engine], raw, Path(directory), reference)
                    if i >= 0:
                        samples.setdefault((mode, engine), []).append(sample)
    report = {"runs": args.runs, "warmups": args.warmups, "commands": commands, "modes": {}}
    for (mode, engine), rows in samples.items():
        files = reference[mode == "raw"]
        group = report["modes"].setdefault(mode, {})
        group["source_bytes"] = sum(len(v) for k, v in files.items() if k.endswith((".cpp", ".hpp")))
        group[engine] = {
            "median_wall_ms": statistics.median(r["wall_ms"] for r in rows),
            "median_to_message_ms": statistics.median(r["to_message_ms"] for r in rows),
            "median_exit_ms": statistics.median(r["exit_ms"] for r in rows),
            "median_cpu_ms": {
                k: statistics.median(r["cpu_ms"][k] for r in rows) for k in rows[0]["cpu_ms"]
            },
            "samples": rows,
        }
        if "max_rss_kib" in rows[0]:
            group[engine]["median_max_rss_kib"] = statistics.median(r["max_rss_kib"] for r in rows)
    print(json.dumps(report, indent=2))


if __name__ == "__main__":
    main()
