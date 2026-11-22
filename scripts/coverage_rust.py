#!/usr/bin/env python3
"""Collect Rust workspace coverage using the active toolchain's LLVM tools."""

import argparse
from collections import deque
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile


ROOT = Path(__file__).resolve().parents[1]


def arguments():
    parser = argparse.ArgumentParser(
        description=__doc__,
        epilog=(
            "Install cargo-llvm-cov and the llvm-tools-preview rustup component "
            "for the active toolchain. On Windows, run with Python and the "
            "x86_64-pc-windows-msvc Rust toolchain from a Visual Studio developer shell. "
            "Pass test harness arguments after --."
        ),
    )
    parser.add_argument(
        "--output-dir",
        type=Path,
        default=ROOT / "target" / "rust-coverage",
        help="parent directory for independent runs (default: target/rust-coverage)",
    )
    parser.add_argument("-p", "--package", action="append", help="select a Cargo package")
    parser.add_argument("--test", action="append", help="select an integration test binary")
    parser.add_argument("--lib", action="store_true", help="select library tests")
    parser.add_argument("-j", "--jobs", help="Cargo build jobs")
    parser.add_argument("--target", help="Cargo target triple")
    parser.add_argument("--features", action="append", help="enable Cargo features")
    parser.add_argument("--no-default-features", action="store_true")
    parser.add_argument("--all-features", action="store_true")

    argv = sys.argv[1:]
    if "--" in argv:
        split = argv.index("--")
        return parser.parse_args(argv[:split]), argv[split:]
    return parser.parse_args(argv), []


def tool_output(command):
    return subprocess.check_output(command, cwd=ROOT, encoding="utf-8").strip()


def run_logged(command, env, log):
    result = subprocess.run(command, cwd=ROOT, env=env, stdout=log, stderr=subprocess.STDOUT)
    log.flush()
    if result.returncode:
        with Path(log.name).open(encoding="utf-8", errors="replace") as output:
            sys.stderr.writelines(deque(output, maxlen=30))
        raise subprocess.CalledProcessError(result.returncode, command)


def collect(args, harness_args):
    commit = tool_output(["git", "rev-parse", "HEAD"])
    compiler = tool_output(["rustc", "-vV"])
    host = next(line[len("host: "):] for line in compiler.splitlines() if line.startswith("host: "))
    target = args.target or os.environ.get("CARGO_BUILD_TARGET") or host
    cargo = ["cargo", "llvm-cov"]
    cargo_llvm_cov = tool_output([*cargo, "--version"])

    scope = ["--target", target] if target != host or args.target else []
    for package in args.package or []:
        scope.extend(["--package", package])
    tests = [*cargo, "--locked", "--no-fail-fast", "--no-report", *scope]
    if not args.package:
        tests.append("--workspace")
    if args.jobs is not None:
        tests.extend(["--jobs", args.jobs])
    if args.lib:
        tests.append("--lib")
    for name in args.test or []:
        tests.extend(["--test", name])
    for features in args.features or []:
        tests.extend(["--features", features])
    if args.no_default_features:
        tests.append("--no-default-features")
    if args.all_features:
        tests.append("--all-features")
    tests.extend(harness_args)

    parent = args.output_dir.resolve() / target
    parent.mkdir(parents=True, exist_ok=True)
    run_dir = Path(tempfile.mkdtemp(prefix=f"{commit[:8]}-", dir=parent))
    print(f"Coverage run: {run_dir}", flush=True)

    env = dict(os.environ, CARGO_TARGET_DIR=str(run_dir / "build"), CARGO_TERM_COLOR="never")
    # A shell using cargo llvm-cov show-env may have exported profile paths.
    for variable in ("CARGO_LLVM_COV_TARGET_DIR", "CARGO_LLVM_COV_BUILD_DIR", "LLVM_PROFILE_FILE"):
        env.pop(variable, None)
    metadata = {
        "commit": commit,
        "tracked_changes": tool_output(["git", "status", "--short", "--untracked-files=no"]),
        "submodules": tool_output(["git", "submodule", "status", "--recursive"]),
        "host": host,
        "target": target,
        "rustc": compiler,
        "cargo": tool_output(["cargo", "--version"]),
        "cargo_llvm_cov": cargo_llvm_cov,
        "test_command": tests,
    }
    (run_dir / "build-info.json").write_text(json.dumps(metadata, indent=2) + "\n", encoding="utf-8")

    with (run_dir / "tests.log").open("wb") as log:
        run_logged(tests, env, log)

    report = [*cargo, "report", "--locked", *scope]
    with (run_dir / "reports.log").open("wb") as log:
        for name, option in (("coverage.json", "--json"), ("coverage.lcov", "--lcov")):
            run_logged([*report, option, "--output-path", str(run_dir / name)], env, log)
    with (run_dir / "coverage-summary.txt").open("wb") as log:
        run_logged([*report, "--show-missing-lines"], env, log)
    print(f"Coverage reports: {run_dir}")


def main():
    try:
        collect(*arguments())
    except subprocess.CalledProcessError as error:
        print(f"Coverage command failed with exit status {error.returncode}", file=sys.stderr)
        return error.returncode
    except OSError as error:
        print(error, file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
