#!/usr/bin/env python3
"""Keep heaptrack's stdout diagnostics out of a newline-delimited MCP child."""

import argparse
import json
import os
import signal
import subprocess
import sys


def arguments():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--output", required=True)
    parser.add_argument("command", nargs=argparse.REMAINDER)
    args = parser.parse_args()
    if args.command and args.command[0] == "--":
        args.command.pop(0)
    if not args.command:
        parser.error("a debuggee command is required after --")
    return args


def main():
    args = arguments()
    child = subprocess.Popen(
        ["heaptrack", "-o", args.output, *args.command],
        stdin=sys.stdin.buffer,
        stdout=subprocess.PIPE,
        start_new_session=True,
    )

    def terminate(_signum, _frame):
        try:
            os.killpg(child.pid, signal.SIGTERM)
        except ProcessLookupError:
            pass

    signal.signal(signal.SIGTERM, terminate)
    assert child.stdout is not None
    for line in child.stdout:
        try:
            json.loads(line)
        except (UnicodeDecodeError, json.JSONDecodeError):
            sys.stderr.buffer.write(line)
            sys.stderr.buffer.flush()
        else:
            sys.stdout.buffer.write(line)
            sys.stdout.buffer.flush()
    return child.wait()


if __name__ == "__main__":
    sys.exit(main())
