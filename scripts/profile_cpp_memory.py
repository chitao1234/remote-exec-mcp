#!/usr/bin/env python3
"""Profile a Linux C++ daemon under verified concurrent exec workloads."""

import argparse
from array import array
from collections import Counter
from datetime import datetime, timezone
import hashlib
import json
import os
from pathlib import Path
import platform
import re
import shutil
import signal
import subprocess
import sys
import tempfile
import time

from profile_rust_memory import (
    ROOT,
    allocation_summary,
    checked_tool,
    command_version,
    executable_from_cargo_build,
    run_logged,
)

CPP = ROOT / "crates" / "remote-exec-daemon-cpp"
CXXFLAGS = "-std=c++11 -O2 -g -Wall -Wextra"
PHASE_WINDOWS = {
    "idle": ("connected_idle", "sessions_open"),
    "open": ("sessions_open", "gate_opened"),
    "terminal": ("all_terminal", "all_released"),
    "released": ("all_released", "finished"),
}
# Use the early part of each quiet window, before the next transition begins.
PHASE_SAMPLE_NS = 200_000_000

WORKER = """\
import os
import sys
import time
from pathlib import Path

index, output, interval_ms, cpu_ms = map(int, sys.argv[1:])
pattern = b"abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-"
block = (pattern[index % len(pattern):] + pattern[:index % len(pattern)]) * 256
while not Path("start").exists():
    time.sleep(0.005)
deadline = time.monotonic()
for offset in range(0, output, len(block)):
    pending = memoryview(block)[:min(len(block), output - offset)]
    first_write = time.time_ns() if offset == 0 else None
    while pending:
        pending = pending[os.write(1, pending):]
    if first_write is not None:
        Path(f"first-write-{index}").write_text(str(first_write))
    if interval_ms and offset + len(block) < output:
        stop_cpu = time.process_time() + interval_ms * cpu_ms / 1_000_000
        while time.process_time() < stop_cpu:
            pass
        deadline += interval_ms / 1000
        time.sleep(max(0, deadline - time.monotonic()))
"""


def arguments():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--output-dir", type=Path, default=ROOT / "target/cpp-memory-profile")
    parser.add_argument("--daemon", type=Path, help="use an existing daemon with DWARF symbols")
    parser.add_argument("--cxx", default="c++", help="compiler for the default Linux build")
    parser.add_argument("--jobs", type=int, default=min(os.cpu_count() or 1, 8))
    parser.add_argument("--mode", choices=("paced", "burst", "both"), default="both")
    parser.add_argument("--commands", type=int, default=8)
    parser.add_argument("--output-bytes", type=int, default=1920 * 1024, help="per command")
    parser.add_argument("--interval-ms", type=int, default=250, help="time between paced 16 KiB writes")
    parser.add_argument("--cpu-ms-per-second", type=int, default=250, help="paced worker CPU budget")
    args = parser.parse_args()
    if min(args.jobs, args.commands, args.output_bytes, args.interval_ms) < 1:
        parser.error("jobs, commands, output-bytes and interval-ms must be positive")
    if not 0 <= args.cpu_ms_per_second <= 1000:
        parser.error("cpu-ms-per-second must be between 0 and 1000")
    return args


def dump_json(path, data):
    path.write_text(json.dumps(data, indent=2) + "\n", encoding="utf-8")


def git_output(*args):
    return subprocess.check_output(["git", *args], cwd=ROOT, text=True).strip()


def prepare(args, output, run, env):
    metadata = {}
    if args.daemon:
        source = args.daemon.resolve(strict=True)
        metadata["supplied_daemon"] = str(source)
    else:
        compiler = Path(checked_tool(args.cxx)).absolute()
        version = command_version([compiler, "--version"])
        build_key = hashlib.sha256(f"{compiler}\n{version}\n{CXXFLAGS}".encode()).hexdigest()[:12]
        build = output / "build" / f"cpp-{build_key}"
        source = build / "remote-exec-daemon-cpp"
        build_command = [
            "make", "-C", str(CPP), "-j", str(args.jobs), f"BUILD_DIR={build}",
            f"CXX={compiler}", f"PROD_CXXFLAGS={CXXFLAGS}", "TLS=off", str(source),
        ]
        run_logged(build_command, env, run / "cpp-build.log")
        metadata.update(compiler=version, build_command=build_command, tls="off")
        shutil.copyfile(build / "build.config", run / "cpp-build.config")

    binary = run / "remote-exec-daemon-cpp"
    shutil.copy2(source, binary)
    sections = subprocess.check_output(["readelf", "-SW", binary], text=True)
    if not re.search(r"\.(?:debug|zdebug)_line\b", sections):
        raise ValueError(f"{source} lacks DWARF source lines, rebuild with debug symbols")
    notes = subprocess.check_output(["readelf", "-n", binary], text=True)
    build_id = re.search(r"Build ID:\s+(\S+)", notes)
    with binary.open("rb") as file:
        metadata["sha256"] = hashlib.file_digest(file, "sha256").hexdigest()
    metadata["build_id"] = build_id[1] if build_id else None

    client_env = dict(env, CARGO_TARGET_DIR=str(output / "build/client"), CARGO_INCREMENTAL="0")
    client_log = run / "client-build.log"
    run_logged(
        ["cargo", "test", "--locked", "-p", "remote-exec-daemon", "--test",
         "memory_profile", "--release", "--no-run", "--message-format=json"],
        client_env, client_log,
    )
    client = executable_from_cargo_build(client_log)
    with client.open("rb") as file:
        metadata["mux_client_sha256"] = hashlib.file_digest(file, "sha256").hexdigest()
    return binary, client, metadata


def child_pid(launcher, binary):
    candidates = [launcher.pid]
    children = Path(f"/proc/{launcher.pid}/task/{launcher.pid}/children")
    try:
        candidates.extend(map(int, children.read_text().split()))
    except FileNotFoundError:
        pass
    for pid in candidates:
        try:
            if Path(f"/proc/{pid}/exe").resolve(strict=True) == binary:
                return pid
        except FileNotFoundError:
            pass
    return None


def trace_origin_ns(pid):
    # /proc starttime is in boot ticks. Heaptrack starts its clock in the
    # daemon's preload initializer. Quiet phase samples allow for that offset.
    stat = Path(f"/proc/{pid}/stat").read_text().rsplit(") ", 1)[1].split()
    age_ns = int(stat[19]) * 1_000_000_000 // os.sysconf("SC_CLK_TCK")
    return time.time_ns() - time.clock_gettime_ns(time.CLOCK_BOOTTIME) + age_ns


def rss_sample(pid):
    sample = {"time_ns": time.time_ns()}
    for file, fields in (("status", ("VmRSS", "VmHWM", "Threads")), ("smaps_rollup", ("Pss",))):
        for line in Path(f"/proc/{pid}/{file}").read_text().splitlines():
            key, _, value = line.partition(":")
            if key in fields:
                number = int(value.split()[0])
                sample[key] = number if key == "Threads" else number * 1024
    return sample


def configure(directory):
    config = directory / "daemon.ini"
    config.write_text(
        "target = memory-profile\ntransport = http\nlisten_host = 127.0.0.1\n"
        "listen_port = 0\npty = none\n"
        f"default_workdir = {directory}\nstate_dir = {directory / 'state'}\n"
        f"test_bound_addr_file = {directory / 'bound-address'}\n"
        f"exec_replay_dir = {directory / 'replay'}\n",
        encoding="utf-8",
    )
    (directory / "worker.py").write_text(WORKER, encoding="utf-8")
    return config


def exercise(binary, client, directory, args, mode, heaptrack, env):
    directory.mkdir()
    interval_ms = args.interval_ms if mode == "paced" else 0
    config = configure(directory)
    capture = directory / "daemon.heaptrack"
    command = [binary, config]
    if heaptrack:
        command = [heaptrack, "--record-only", "-o", capture, *command]

    client_env = dict(
        env,
        REMOTE_EXEC_CPP_PROFILE_DIR=str(directory),
        REMOTE_EXEC_MEMORY_PROFILE_COMMANDS=str(args.commands),
        REMOTE_EXEC_MEMORY_PROFILE_OUTPUT_BYTES=str(args.output_bytes),
        REMOTE_EXEC_CPP_PROFILE_INTERVAL_MS=str(interval_ms),
        REMOTE_EXEC_CPP_PROFILE_CPU_MS_PER_SECOND=str(args.cpu_ms_per_second),
    )
    samples = []
    pid = None
    with (directory / "daemon.log").open("w") as daemon_log:
        daemon = subprocess.Popen(
            command, env=env, stdout=daemon_log, stderr=subprocess.STDOUT, start_new_session=True,
        )
        try:
            deadline = time.monotonic() + 30
            while time.monotonic() < deadline and daemon.poll() is None:
                pid = child_pid(daemon, binary)
                address = directory / "bound-address"
                if pid and address.exists() and address.stat().st_size:
                    break
                time.sleep(0.025)
            else:
                raise RuntimeError(f"daemon startup failed, see {daemon_log.name}")
            origin = trace_origin_ns(pid)
            with (directory / "workload.log").open("w") as client_log:
                with subprocess.Popen(
                    [client, "cpp::cpp_daemon_profile_load", "--ignored", "--exact", "--nocapture"],
                    env=client_env, stdout=client_log, stderr=subprocess.STDOUT,
                ) as workload:
                    chunks = (args.output_bytes + 16383) // 16384
                    deadline = time.monotonic() + 90 + chunks * interval_ms / 1000 * 3
                    try:
                        while workload.poll() is None and time.monotonic() < deadline:
                            if daemon.poll() is not None:
                                raise RuntimeError(f"daemon stopped during workload, see {daemon_log.name}")
                            if not heaptrack:
                                samples.append(rss_sample(pid))
                            time.sleep(0.05)
                        if workload.poll() != 0:
                            raise RuntimeError(f"workload failed or timed out, see {client_log.name}")
                    finally:
                        if workload.poll() is None:
                            workload.kill()
            os.kill(pid, signal.SIGTERM)
            if daemon.wait(timeout=30) != 0:
                raise RuntimeError(f"daemon shutdown failed, see {daemon_log.name}")
        finally:
            if daemon.poll() is None:
                if pid is not None:
                    try:
                        os.kill(pid, signal.SIGTERM)
                    except ProcessLookupError:
                        pass
                try:
                    daemon.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    os.killpg(daemon.pid, signal.SIGKILL)
                    daemon.wait()

    result = None
    for line in (directory / "workload.log").read_text().splitlines():
        if line.startswith("CPP_PROFILE_RESULT "):
            result = json.loads(line.removeprefix("CPP_PROFILE_RESULT "))
    if result is None or len(result["sessions"]) != args.commands:
        raise RuntimeError(f"missing completed session results in {directory / 'workload.log'}")
    result["bytes"] = sum(item["bytes"] for item in result["sessions"])
    result["mib_per_second"] = result["bytes"] / (1024**2) / (result["elapsed_ms"] / 1000)
    for item in result["sessions"]:
        first_write = int((directory / f"first-write-{item['index']}").read_text())
        item["first_write_to_frame_ms"] = (item.pop("first_received_ns") - first_write) / 1e6
        if item["first_write_to_frame_ms"] < 0:
            raise RuntimeError("wall clock moved during first output measurement")
    dump_json(directory / "workload.json", result)
    if samples:
        dump_json(directory / "process-memory.json", samples)
    return result, origin, samples


def source_site(symbol, file, line):
    marker = "crates/remote-exec-daemon-cpp/"
    relative = file.partition(marker)[2] if marker in file else file
    if not line or not relative.startswith(("src/", "include/", "./src/", "./include/")):
        return None
    relative = relative.removeprefix("./")
    if not (CPP / relative).is_file():
        return None
    return f"{symbol} ({relative}:{line})"


def read_trace(path, origin, phases, env):
    strings = [""]
    frames = [()]
    traces = [(0, 0)]
    locations = {}
    sizes = []
    owners = []
    events = array("i")
    calls = Counter()
    requested = Counter()
    live = Counter()
    snapshots = {}
    allocation_snapshots = {}
    timeline = []
    heap = peak = peak_event = 0
    pending_samples = sorted(
        (phases[start] + PHASE_SAMPLE_NS, label) for label, (start, _) in PHASE_WINDOWS.items()
    )

    def owner(trace):
        if trace not in locations:
            visited = trace
            project = []
            while visited and len(project) < 2:
                ip, visited = traces[visited]
                for symbol, file, line in frames[ip]:
                    if file:
                        site = source_site(strings[symbol], strings[file], line)
                        if site and site not in project:
                            project.append(site)
                            if len(project) == 2:
                                break
            locations[trace] = tuple(project)
        return locations[trace]

    with subprocess.Popen(
        ["zstd", "-dc", path], stdout=subprocess.PIPE, text=True, errors="replace", env=env,
    ) as decoder:
        header = decoder.stdout.readline().split()
        if len(header) != 3 or header[0] != "v" or header[-1] != "3":
            decoder.kill()
            raise ValueError(f"unsupported heaptrack trace header in {path}: {header}")
        try:
            for line in decoder.stdout:
                kind, _, payload = line.rstrip("\n").partition(" ")
                if kind == "s":
                    strings.append(payload.partition(" ")[2])
                elif kind == "i":
                    fields = [int(item, 16) for item in payload.split()]
                    frames.append(tuple(zip(fields[2::3], fields[3::3], fields[4::3])))
                elif kind == "t":
                    traces.append(tuple(int(item, 16) for item in payload.split()))
                elif kind == "a":
                    size, trace = (int(item, 16) for item in payload.split())
                    sizes.append(size)
                    owners.append(owner(trace))
                elif kind in {"+", "-"}:
                    index = int(payload, 16)
                    size = sizes[index]
                    site = owners[index]
                    if kind == "+":
                        events.append(index + 1)
                        calls[site] += 1
                        requested[site] += size
                        live[site] += size
                        heap += size
                        if heap > peak:
                            peak = heap
                            peak_event = len(events)
                    else:
                        events.append(-index - 1)
                        live[site] -= size
                        heap -= size
                elif kind == "c":
                    trace_ms = int(payload, 16)
                    wall_ns = origin + trace_ms * 1_000_000
                    timeline.append({"trace_ms": trace_ms, "live_bytes": heap})
                    while pending_samples and pending_samples[0][0] <= wall_ns:
                        _, label = pending_samples.pop(0)
                        if wall_ns >= phases[PHASE_WINDOWS[label][1]]:
                            raise RuntimeError(f"heaptrack missed the {label} phase in {path}")
                        snapshots[label] = (trace_ms, heap, live.copy())
                        if label in ("open", "terminal"):
                            allocation_snapshots[label] = (calls.copy(), requested.copy())
        except BaseException:
            decoder.kill()
            raise
        if decoder.wait() != 0:
            raise RuntimeError(f"unable to read {path}")

    if pending_samples:
        raise RuntimeError(f"heaptrack trace ended before the final workload phase in {path}")

    peak_sites = Counter()
    for delta in memoryview(events)[:peak_event]:
        index = abs(delta) - 1
        peak_sites[owners[index]] += sizes[index] if delta > 0 else -sizes[index]

    def ranking(values, limit=15):
        return [
            {"site": site[0], "caller": site[1] if len(site) > 1 else None, "value": value}
            for site, value in values.most_common()
            if site and value > 0
        ][:limit]

    # A meaningful profile needs at least one source-resolved project frame.
    if not any(calls[site] for site in calls if site):
        raise RuntimeError(f"no C++ project source lines resolved for {path}")
    open_calls, open_bytes = allocation_snapshots["open"]
    terminal_calls, terminal_bytes = allocation_snapshots["terminal"]
    active_calls = terminal_calls - open_calls
    active_bytes = terminal_bytes - open_bytes
    retained = snapshots["released"][2].copy()
    retained.subtract(snapshots["idle"][2])
    return {
        "allocation_calls": calls.total(),
        "requested_bytes": requested.total(),
        "peak_live_bytes": peak,
        "unattributed": {
            "allocation_calls": calls[()],
            "requested_bytes": requested[()],
            "peak_live_bytes": peak_sites[()],
        },
        "top_allocation_calls": ranking(calls),
        "top_requested_bytes": ranking(requested),
        "top_peak_live_bytes": ranking(peak_sites),
        "active_between_open_and_terminal_samples": {
            "allocation_calls": active_calls.total(),
            "requested_bytes": active_bytes.total(),
            "top_allocation_calls": ranking(active_calls),
            "top_requested_bytes": ranking(active_bytes),
        },
        "released_minus_idle_bytes": retained.total(),
        "top_released_growth_bytes": ranking(retained),
        "phase_samples": {
            phase: {
                "trace_ms": at,
                "live_bytes": total,
                "unattributed_live_bytes": sites[()],
                "top_live_bytes": ranking(sites),
            }
            for phase, (at, total, sites) in snapshots.items()
        },
    }, timeline


def analyze(directory, origin, workload, heaptrack_print, env):
    path = directory / "daemon.heaptrack.zst"
    if not path.is_file():
        raise RuntimeError(f"missing compressed heaptrack trace: {path}")
    for metric in ("allocations", "peak"):
        run_logged(
            [heaptrack_print, "--file", str(path), "--flamegraph-cost-type", metric,
             "--print-flamegraph", str(directory / f"{metric}.folded")],
            env, directory / f"{metric}.log",
        )
    summary = directory / "heaptrack-summary.txt"
    run_logged([heaptrack_print, "--file", str(path)], env, summary)
    findings, timeline = read_trace(path, origin, workload["phases_ns"], env)
    reported = allocation_summary(summary)
    if findings["allocation_calls"] != reported["allocation_calls"]:
        raise RuntimeError(f"allocation event count disagrees with heaptrack for {path}")
    findings["approximate_trace_origin_ns"] = origin
    findings["calls_per_mib"] = findings["allocation_calls"] * 1024**2 / workload["bytes"]
    dump_json(directory / "heap.json", findings)
    dump_json(directory / "heap-timeline.json", timeline)
    return findings


def report_text(mode, heap, native, memory):
    def callsite(site):
        symbol, _, location = site.rpartition(" (")
        name = symbol.partition("(")[0]
        if len(name) > 100:
            name = name[:97] + "..."
        return f"{name} ({location}"

    session_delays = [item["first_write_to_frame_ms"] for item in native["sessions"]]
    active = heap["active_between_open_and_terminal_samples"]
    lines = [
        f"{mode}: {native['bytes']} bytes verified across {len(session_delays)} exec sessions",
        f"Uninstrumented throughput: {native['mib_per_second']:.2f} MiB/s",
        f"Uninstrumented first write to complete output frame: "
        f"{min(session_delays):.2f}–{max(session_delays):.2f} ms",
        f"Uninstrumented peak sampled RSS/PSS: "
        f"{max(row['VmRSS'] for row in memory):,} / {max(row['Pss'] for row in memory):,} bytes",
        f"Heap: {heap['allocation_calls']:,} allocation calls "
        f"({heap['calls_per_mib']:.0f}/MiB), "
        f"{heap['requested_bytes']:,} cumulative requested bytes, "
        f"{heap['peak_live_bytes']:,} peak live bytes",
        f"Between open and terminal samples: {active['allocation_calls']:,} calls, "
        f"{active['requested_bytes']:,} requested bytes",
        f"Unattributed calls: {heap['unattributed']['allocation_calls'] / heap['allocation_calls']:.1%}",
        "Live bytes in quiet phases (heaptrack clock aligned to Linux process start):",
    ]
    for phase, sample in heap["phase_samples"].items():
        lines.append(f"  {phase}: {sample['live_bytes']:,}")
    lines.append(f"  released minus idle: {heap['released_minus_idle_bytes']:+,}")
    for label, rows in (
        ("Active allocation calls", active["top_allocation_calls"]),
        ("Active cumulative requested bytes", active["top_requested_bytes"]),
        ("Peak live bytes", heap["top_peak_live_bytes"]),
        ("Additional live bytes after release compared with idle", heap["top_released_growth_bytes"]),
    ):
        lines.extend(("", label))
        for row in rows[:8]:
            caller = f" <- {callsite(row['caller'])}" if row["caller"] else ""
            lines.append(f"  {row['value']:>12,}  {callsite(row['site'])}{caller}")
    return "\n".join(lines)


def main():
    args = arguments()
    if sys.platform != "linux":
        raise RuntimeError("C++ heap profiling requires Linux")
    heaptrack = checked_tool("heaptrack")
    heaptrack_print = checked_tool("heaptrack_print")
    checked_tool("zstd")
    checked_tool("readelf")
    output = args.output_dir.resolve()
    output.mkdir(parents=True, exist_ok=True)
    prefix = datetime.now(timezone.utc).strftime("%Y%m%dT%H%M%SZ-")
    run = Path(tempfile.mkdtemp(prefix=prefix, dir=output))
    print(f"C++ memory profile: {run}", flush=True)
    env = dict(os.environ, LC_ALL="C", CARGO_TERM_COLOR="never")
    binary, client, build = prepare(args, output, run, env)
    modes = ("paced", "burst") if args.mode == "both" else (args.mode,)
    dump_json(
        run / "build-info.json",
        dict(
            build,
            git_commit=git_output("rev-parse", "HEAD"),
            git_status=git_output("status", "--short"),
            platform=platform.platform(),
            heaptrack=command_version([heaptrack, "--version"]),
            workload={
                "commands": args.commands,
                "output_bytes_per_command": args.output_bytes,
                "modes": modes,
                "paced_interval_ms": args.interval_ms,
                "paced_cpu_ms_per_second": args.cpu_ms_per_second,
            },
        ),
    )
    reports = []
    for mode in modes:
        print(f"Running {mode} workload with and without heaptrack", flush=True)
        captured, origin, _ = exercise(binary, client, run / f"{mode}-heap", args, mode, heaptrack, env)
        native, _, samples = exercise(binary, client, run / f"{mode}-native", args, mode, None, env)
        keys = ("index", "bytes", "fnv1a64", "exit_code")
        for left, right in zip(captured["sessions"], native["sessions"]):
            if any(left[key] != right[key] for key in keys):
                raise RuntimeError(f"profiled and native {mode} workloads differ")
        heap = analyze(run / f"{mode}-heap", origin, captured, heaptrack_print, env)
        reports.append(report_text(mode, heap, native, samples))
        (run / "summary.txt").write_text("\n\n".join(reports) + "\n", encoding="utf-8")


if __name__ == "__main__":
    try:
        main()
    except (OSError, RuntimeError, ValueError, subprocess.SubprocessError) as error:
        print(error, file=sys.stderr)
        sys.exit(1)
