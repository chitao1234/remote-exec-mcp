#!/usr/bin/env python3
"""Collect optimized Rust heap-allocation profiles for broker or daemon loads."""

import argparse
from datetime import datetime, timezone
import json
import os
from pathlib import Path
import platform
import re
import shutil
import subprocess
import sys
import tempfile


ROOT = Path(__file__).resolve().parents[1]
PROFILES = {
    "broker": ("remote-exec-broker", 32, 128 * 1024),
    "daemon": ("remote-exec-daemon", 24, 1024 * 1024),
}


def parse_args():
    parser = argparse.ArgumentParser(
        description=__doc__,
        epilog=(
            "Install heaptrack first. Rust symbol names are demangled when rustfilt is available. "
            "Set REMOTE_EXEC_MEMORY_PROFILE_BURST=1 for burst output in daemon profiles. "
            "Examples: "
            "python3 scripts/profile_rust_memory.py broker; "
            "python3 scripts/profile_rust_memory.py daemon."
        ),
    )
    parser.add_argument("component", choices=PROFILES)
    parser.add_argument(
        "--output-dir",
        type=Path,
        default=ROOT / "target" / "rust-memory-profile",
        help="directory for an isolated build and profile artifacts",
    )
    parser.add_argument("--commands", type=int, help="number of commands in the workload")
    parser.add_argument(
        "--output-bytes",
        type=int,
        help="output bytes per command, used to exercise streaming allocations",
    )
    return parser.parse_args()


def checked_tool(name):
    path = shutil.which(name)
    if path is None:
        raise RuntimeError(f"required profiling tool `{name}` is not installed")
    return path


def command_version(command):
    result = subprocess.run(command, check=True, capture_output=True, text=True)
    return (result.stdout or result.stderr).strip().splitlines()[0]


def command_output(command):
    result = subprocess.run(command, check=True, capture_output=True, text=True)
    return (result.stdout or result.stderr).strip()


def run_logged(command, env, log_path, *, cwd=ROOT):
    with log_path.open("wb") as log:
        result = subprocess.run(command, cwd=cwd, env=env, stdout=log, stderr=subprocess.STDOUT)
    if result.returncode:
        tail = log_path.read_text(encoding="utf-8", errors="replace").splitlines()[-40:]
        sys.stderr.write("\n".join(tail) + "\n")
        raise subprocess.CalledProcessError(result.returncode, command)


def executable_from_cargo_build(log_path):
    for line in log_path.read_text(encoding="utf-8", errors="replace").splitlines():
        try:
            event = json.loads(line)
        except json.JSONDecodeError:
            continue
        target = event.get("target", {})
        executable = event.get("executable")
        if event.get("reason") == "compiler-artifact" and target.get("name") == "memory_profile":
            if executable:
                return Path(executable)
    raise RuntimeError(f"Cargo did not report the memory_profile test executable in {log_path}")


def demangle_folded_stacks(raw_path, output_path, rustfilt):
    lines = raw_path.read_text(encoding="utf-8", errors="replace").splitlines()
    symbols = []
    locations = []
    for line_index, line in enumerate(lines):
        if not line:
            continue
        stack, separator, cost = line.rpartition(" ")
        if not separator:
            continue
        frames = stack.split(";")
        for frame_index, frame in enumerate(frames):
            if frame.startswith(("_R", "_ZN")):
                locations.append((line_index, frame_index))
                symbols.append(frame)

    if symbols and rustfilt:
        result = subprocess.run(
            [rustfilt],
            input="\n".join(symbols) + "\n",
            check=True,
            capture_output=True,
            text=True,
        )
        demangled = iter(result.stdout.splitlines())
        for line_index, frame_index in locations:
            stack, _, cost = lines[line_index].rpartition(" ")
            frames = stack.split(";")
            frames[frame_index] = next(demangled)
            lines[line_index] = f"{';'.join(frames)} {cost}"

    output_path.write_text("\n".join(lines) + "\n", encoding="utf-8")


def project_stack_weights(path):
    sites = {}
    total_weight = 0
    project_weight = 0
    rust_hash = re.compile(r"::h[0-9a-f]{16}(?= \(|$)")
    for line in path.read_text(encoding="utf-8", errors="replace").splitlines():
        stack, separator, cost = line.rpartition(" ")
        if not separator:
            continue
        allocation_count = int(cost)
        total_weight += allocation_count
        project_frames = [
            frame
            for frame in stack.split(";")
            if frame.startswith("remote_exec_")
        ]
        if not project_frames:
            continue

        project_weight += allocation_count
        site = rust_hash.sub("", project_frames[-1])
        caller = rust_hash.sub("", project_frames[-2]) if len(project_frames) > 1 else ""
        key = (site, caller)
        sites[key] = sites.get(key, 0) + allocation_count

    return {
        "total_weight": total_weight,
        "project_weight": project_weight,
        "sites": sites,
    }


def ranked_site_rows(load_sites, idle_sites, *, limit):
    keys = load_sites.keys() | idle_sites.keys()
    rows = [
        {
            "site": site,
            "caller": caller,
            "load_allocations": load_sites.get((site, caller), 0),
            "idle_allocations": idle_sites.get((site, caller), 0),
            "load_minus_idle_allocations": load_sites.get((site, caller), 0)
            - idle_sites.get((site, caller), 0),
        }
        for site, caller in keys
    ]
    return sorted(
        rows,
        key=lambda row: (row["load_minus_idle_allocations"], row["load_allocations"]),
        reverse=True,
    )[:limit]


def ranked_peak_rows(peak_sites, *, limit):
    return [
        {"site": site, "caller": caller, "peak_bytes": int(peak_bytes)}
        for (site, caller), peak_bytes in sorted(
            peak_sites.items(), key=lambda item: item[1], reverse=True
        )[:limit]
    ]


def write_folded_profile(heaptrack_print, profile_path, mode_dir, cost_type, rustfilt, env):
    raw_stacks = mode_dir / f"{cost_type}.raw.folded"
    with (mode_dir / f"{cost_type}.flamegraph.log").open("wb") as log:
        result = subprocess.run(
            [
                heaptrack_print,
                "--file",
                str(profile_path),
                "--print-flamegraph",
                str(raw_stacks),
                "--flamegraph-cost-type",
                cost_type,
            ],
            cwd=ROOT,
            env=env,
            stdout=subprocess.DEVNULL,
            stderr=log,
        )
    if result.returncode:
        raise subprocess.CalledProcessError(
            result.returncode, f"heaptrack_print --flamegraph-cost-type {cost_type}"
        )
    demangle_folded_stacks(raw_stacks, mode_dir / f"{cost_type}.folded", rustfilt)


def write_hotspot_reports(run_dir, component, workload):
    modes = {}
    for mode in ("idle", "load"):
        mode_dir = run_dir / mode
        modes[mode] = {
            "summary": allocation_summary(mode_dir / "summary.txt"),
            "allocations": project_stack_weights(mode_dir / "allocations.folded"),
            "peak": project_stack_weights(mode_dir / "peak.folded"),
        }
        if (
            modes[mode]["allocations"]["total_weight"]
            != modes[mode]["summary"]["allocation_calls"]
        ):
            raise RuntimeError(f"folded allocation count disagrees with {mode} summary")

    allocation_rows = ranked_site_rows(
        modes["load"]["allocations"]["sites"],
        modes["idle"]["allocations"]["sites"],
        limit=15,
    )
    peak_rows = ranked_peak_rows(modes["load"]["peak"]["sites"], limit=10)
    total_delta = (
        modes["load"]["allocations"]["total_weight"]
        - modes["idle"]["allocations"]["total_weight"]
    )
    heaptrack_delta = diff_summary(run_dir / "load-vs-idle-summary.txt")
    if total_delta != heaptrack_delta["allocation_calls"]:
        raise RuntimeError("folded allocation delta disagrees with heaptrack diff summary")
    project_delta = (
        modes["load"]["allocations"]["project_weight"]
        - modes["idle"]["allocations"]["project_weight"]
    )
    report = [
        f"Rust allocation hotspots for {component}",
        f"Workload {workload['commands']} commands, {workload['total_output_bytes']} output bytes",
        f"Allocation-call delta {total_delta}, project-attributed delta {project_delta}",
        f"Load peak heap {modes['load']['summary']['peak_heap_bytes']} bytes",
        "Callsite counts use the deepest remote-exec frame in each folded stack.",
        "Peak bytes are live allocations attributed at the observed peak, not cumulative bytes.",
        "",
        "Top load-minus-idle allocation sites",
    ]
    for row in allocation_rows:
        delta = row["load_minus_idle_allocations"]
        share = delta / total_delta * 100 if total_delta > 0 else 0
        caller = f" called by {row['caller']}" if row["caller"] else ""
        report.append(
            f"{delta:>8} ({share:5.1f}%)  {row['site']}{caller}"
        )
    report.extend(("", "Top load peak-memory sites"))
    for row in peak_rows:
        caller = f" called by {row['caller']}" if row["caller"] else ""
        report.append(f"{row['peak_bytes']:>10} bytes  {row['site']}{caller}")

    (run_dir / "hotspots.txt").write_text("\n".join(report) + "\n", encoding="utf-8")
    (run_dir / "hotspots.json").write_text(
        json.dumps(
            {
                "component": component,
                "workload": workload,
                "load_minus_idle_allocation_calls": total_delta,
                "project_load_minus_idle_allocation_calls": project_delta,
                "load_folded_peak_bytes": modes["load"]["peak"]["total_weight"],
                "project_load_folded_peak_bytes": modes["load"]["peak"]["project_weight"],
                "allocation_sites": allocation_rows,
                "load_peak_sites": peak_rows,
            },
            indent=2,
        )
        + "\n",
        encoding="utf-8",
    )


def allocation_summary(path):
    text = path.read_text(encoding="utf-8", errors="replace")
    patterns = {
        "runtime_seconds": r"total runtime: ([\d.]+)s\.",
        "allocation_calls": r"calls to allocation functions: (\d+)",
        "temporary_allocations": r"temporary memory allocations: (\d+)",
        "peak_heap_bytes": r"peak heap memory consumption: ([\d.]+[BKMG]?)",
        "peak_rss_with_heaptrack_bytes": r"peak RSS \(including heaptrack overhead\): ([\d.]+[BKMG]?)",
        "total_leaked_bytes": r"total memory leaked: ([\d.]+[BKMG]?)",
    }
    values = {}
    for name, pattern in patterns.items():
        match = re.search(pattern, text)
        if match is None:
            raise RuntimeError(f"could not parse {name} from heaptrack report {path}")
        value = match.group(1)
        values[name] = float(value) if name == "runtime_seconds" else byte_count(value)
    return values


def byte_count(value):
    match = re.fullmatch(r"([\d.]+)([BKMG]?)", value)
    if match is None:
        raise RuntimeError(f"unrecognized heaptrack size `{value}`")
    amount = float(match.group(1))
    scale = {"": 1, "B": 1, "K": 1024, "M": 1024**2, "G": 1024**3}[match.group(2)]
    return round(amount * scale)


def diff_summary(path):
    text = path.read_text(encoding="utf-8", errors="replace")
    patterns = {
        "allocation_calls": r"calls to allocation functions: (-?\d+)",
        "temporary_allocations": r"temporary memory allocations: (-?\d+)",
        "peak_heap_bytes": r"peak heap memory consumption: ([\d.]+[BKMG]?)",
    }
    values = {}
    for name, pattern in patterns.items():
        match = re.search(pattern, text)
        if match is None:
            raise RuntimeError(f"could not parse {name} from heaptrack diff {path}")
        value = match.group(1)
        values[name] = byte_count(value) if name == "peak_heap_bytes" else int(value)
    return values


def collect(args):
    if sys.platform != "linux":
        raise RuntimeError("heaptrack collection currently requires Linux")
    heaptrack = checked_tool("heaptrack")
    heaptrack_print = checked_tool("heaptrack_print")
    rustfilt = shutil.which("rustfilt")
    package, default_commands, default_output_bytes = PROFILES[args.component]
    commands = args.commands if args.commands is not None else default_commands
    output_bytes = args.output_bytes if args.output_bytes is not None else default_output_bytes
    if commands < 1 or output_bytes < 1:
        raise ValueError("commands and output-bytes must both be positive")

    parent = args.output_dir.resolve() / args.component
    parent.mkdir(parents=True, exist_ok=True)
    run_dir = Path(tempfile.mkdtemp(prefix=datetime.now(timezone.utc).strftime("%Y%m%dT%H%M%SZ-"), dir=parent))
    profile_dir = run_dir / "profiles"
    profile_dir.mkdir()
    target_dir = args.output_dir.resolve() / "build" / args.component
    target_dir.mkdir(parents=True, exist_ok=True)
    env = dict(os.environ)
    env.update(
        {
            "CARGO_TARGET_DIR": str(target_dir),
            "CARGO_PROFILE_RELEASE_DEBUG": "2",
            "CARGO_PROFILE_RELEASE_STRIP": "none",
            "CARGO_INCREMENTAL": "0",
            "CARGO_TERM_COLOR": "never",
            "REMOTE_EXEC_MEMORY_PROFILE_DIR": str(profile_dir),
            "REMOTE_EXEC_MEMORY_PROFILE_COMMANDS": str(commands),
            "REMOTE_EXEC_MEMORY_PROFILE_OUTPUT_BYTES": str(output_bytes),
        }
    )
    for name in ("CARGO_LLVM_COV_TARGET_DIR", "CARGO_LLVM_COV_BUILD_DIR", "LLVM_PROFILE_FILE"):
        env.pop(name, None)

    cargo = [
        "cargo",
        "test",
        "--locked",
        "--package",
        package,
        "--test",
        "memory_profile",
        "--release",
        "--no-run",
        "--message-format=json",
    ]
    run_logged(cargo, env, run_dir / "build.log")
    test_executable = executable_from_cargo_build(run_dir / "build.log")

    metadata = {
        "component": args.component,
        "package": package,
        "commands": commands,
        "output_bytes_per_command": output_bytes,
        "total_output_bytes": commands * output_bytes,
        "load_pattern": (
            "exec_command against a mux stub, retain all sessions, then finish them concurrently"
            if args.component == "broker"
            else (
                "start all daemon commands behind a shared gate, then emit 16 KiB ASCII chunks in one burst"
                if os.environ.get("REMOTE_EXEC_MEMORY_PROFILE_BURST") is not None
                else "start all daemon commands behind a shared gate, then emit 16 KiB ASCII chunks every 10 ms"
            )
        ),
        "collected_at_utc": datetime.now(timezone.utc).isoformat(),
        "git_commit": subprocess.check_output(["git", "rev-parse", "HEAD"], cwd=ROOT, text=True).strip(),
        "git_status": subprocess.check_output(
            ["git", "status", "--short"], cwd=ROOT, text=True
        ).strip(),
        "rustc": command_output(["rustc", "-vV"]),
        "cargo": command_version(["cargo", "--version"]),
        "heaptrack": command_version([heaptrack, "--version"]),
        "heaptrack_print": command_version([heaptrack_print, "--version"]),
        "rustfilt": command_version([rustfilt, "--version"]) if rustfilt else None,
        "test_executable": str(test_executable),
        "target_dir": str(target_dir),
        "profile_dir": str(profile_dir),
        "platform": platform.platform(),
        "machine": platform.machine(),
        "logical_cpu_count": os.cpu_count(),
        "release_debug_info": 2,
        "release_strip": "none",
    }
    (run_dir / "build-info.json").write_text(json.dumps(metadata, indent=2) + "\n", encoding="utf-8")

    test_filter = f"{args.component}_profile_load"
    test_command = [
        "cargo",
        "test",
        "--locked",
        "--package",
        package,
        "--test",
        "memory_profile",
        "--release",
        "--",
        test_filter,
        "--ignored",
        "--exact",
        "--nocapture",
    ]
    for profile_mode in ("idle", "load"):
        mode_env = dict(env, REMOTE_EXEC_MEMORY_PROFILE_MODE=profile_mode)
        run_logged(test_command, mode_env, run_dir / f"{profile_mode}.log")

    profiles = {}
    for profile_mode in ("idle", "load"):
        profile_path = profile_dir / f"{args.component}-{profile_mode}.heaptrack.zst"
        if not profile_path.is_file():
            raise RuntimeError(f"profile was not produced: {profile_path}")
        profiles[profile_mode] = profile_path
        mode_dir = run_dir / profile_mode
        mode_dir.mkdir()
        for label, options in (
            ("allocations.txt", ["--print-allocators", "-n", "50"]),
            ("peaks.txt", ["--print-peaks", "-n", "30"]),
            ("temporary.txt", ["--print-temporary", "-n", "50"]),
            ("summary.txt", []),
        ):
            command = [heaptrack_print, "--file", str(profile_path), *options]
            run_logged(command, env, mode_dir / label)

        for cost_type in ("allocations", "peak"):
            write_folded_profile(
                heaptrack_print, profile_path, mode_dir, cost_type, rustfilt, env
            )

    diff = subprocess.run(
        [
            heaptrack_print,
            "--file",
            str(profiles["load"]),
            "--diff",
            str(profiles["idle"]),
        ],
        cwd=ROOT,
        env=env,
        capture_output=True,
        text=True,
    )
    if diff.returncode:
        sys.stderr.write(diff.stdout[-2000:])
        sys.stderr.write(diff.stderr[-2000:])
        raise subprocess.CalledProcessError(diff.returncode, "heaptrack_print --diff")
    diff_lines = diff.stdout.splitlines()
    summary_start = next(
        (index for index, line in enumerate(diff_lines) if line.startswith("total runtime:")),
        None,
    )
    if summary_start is None:
        raise RuntimeError("heaptrack_print --diff did not produce its aggregate summary")
    diff_summary_path = run_dir / "load-vs-idle-summary.txt"
    diff_summary_path.write_text(
        "Aggregate diff values only. Allocation stacks are in load/allocations.txt.\n\n"
        + "\n".join(diff_lines[summary_start:])
        + "\n",
        encoding="utf-8",
    )
    measurements = {
        "idle": allocation_summary(run_dir / "idle" / "summary.txt"),
        "load": allocation_summary(run_dir / "load" / "summary.txt"),
        "load_minus_idle": diff_summary(diff_summary_path),
        "workload": {
            "commands": commands,
            "output_bytes_per_command": output_bytes,
            "total_output_bytes": commands * output_bytes,
            "load_pattern": metadata["load_pattern"],
        },
    }
    (run_dir / "measurements.json").write_text(
        json.dumps(measurements, indent=2) + "\n", encoding="utf-8"
    )
    write_hotspot_reports(run_dir, args.component, measurements["workload"])
    metadata["profile_bytes"] = {
        mode: path.stat().st_size for mode, path in profiles.items()
    }
    (run_dir / "build-info.json").write_text(json.dumps(metadata, indent=2) + "\n", encoding="utf-8")
    print(f"Memory profile: {run_dir}")


def main():
    try:
        collect(parse_args())
    except (OSError, RuntimeError, ValueError, subprocess.CalledProcessError) as error:
        print(error, file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
