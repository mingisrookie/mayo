#!/usr/bin/env python3
"""Observe an unmodified Linux MayoConv import, without mesh, export or GUI.

This works with official Mayo 0.10.0, which has no --loading-report option.
The Imported marker is observed at the process output pipe, so its timestamp
includes process startup and output delivery. It is not a GUI-ready endpoint.
The normal CLI import also does not exercise Mayo's progressive GUI pipeline.
No source model or derived geometry is copied into the evidence directory.
"""

import argparse
import datetime
import hashlib
import json
import os
from pathlib import Path
import re
import signal
import subprocess
import sys
import threading
import time


def utc_now():
    return datetime.datetime.now(datetime.timezone.utc).isoformat()


def write_json(path, value):
    path.write_text(json.dumps(value, indent=2) + "\n", encoding="utf-8")


def read_process_sample(pid, elapsed_ms):
    """Linux /proc values; unavailable fields remain null, never zero."""
    result = {"elapsed_ms": elapsed_ms, "rss_bytes": None,
              "peak_rss_bytes": None, "cpu_ms": None, "threads": None}
    try:
        status = Path(f"/proc/{pid}/status").read_text()
        for field, key in (("VmRSS", "rss_bytes"), ("VmHWM", "peak_rss_bytes")):
            match = re.search(rf"^{field}:\s+(\d+)\s+kB$", status, re.M)
            if match:
                result[key] = int(match[1]) * 1024
        match = re.search(r"^Threads:\s+(\d+)$", status, re.M)
        if match:
            result["threads"] = int(match[1])
        # The command name in stat can itself contain spaces or parentheses.
        stat = Path(f"/proc/{pid}/stat").read_text().rsplit(") ", 1)[1].split()
        result["cpu_ms"] = (int(stat[11]) + int(stat[12])) * 1000 / os.sysconf("SC_CLK_TCK")
    except (OSError, IndexError, ValueError):
        pass
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--exe", type=Path, required=True, help="Unmodified mayo-conv executable")
    parser.add_argument("--file", type=Path, required=True, help="STEP file read in place")
    parser.add_argument("--out", type=Path, required=True, help="New, private evidence directory")
    parser.add_argument("--label", required=True, help="Version/build label, e.g. official-v0.10.0-release")
    parser.add_argument("--settings", type=Path, help="Optional identical INI for all compared runs")
    parser.add_argument("--allocator-preload", type=Path,
                        help="Explicit allocator .so injected only into the measured child; default: no LD_PRELOAD")
    parser.add_argument("--timeout-seconds", type=float, default=2400)
    parser.add_argument("--sample-ms", type=float, default=250)
    parser.add_argument("--max-rss-mib", type=float, help="Optional protective process RSS limit")
    args = parser.parse_args()
    if sys.platform != "linux" or not hasattr(os, "wait4"):
        parser.error("This observer requires Linux /proc and wait4; it does not run Windows binaries.")
    if args.timeout_seconds <= 0 or args.sample_ms <= 0:
        parser.error("Timeout and sample interval must be positive.")
    if args.max_rss_mib is not None and args.max_rss_mib <= 0:
        parser.error("RSS limit must be positive when provided.")
    executable = args.exe.resolve(strict=True)
    model = args.file.resolve(strict=True)
    if not executable.is_file() or not os.access(executable, os.X_OK):
        parser.error("--exe must be an executable file.")
    if not model.is_file():
        parser.error("--file must be a regular file.")
    child_environment = os.environ.copy()
    inherited_preload = child_environment.pop("LD_PRELOAD", None)
    allocator = {"mode": "no_child_preload", "path": None, "sha256": None,
                 "parent_ld_preload": inherited_preload,
                 "note": "This records preload configuration, not OCCT's compiled allocator type."}
    if args.allocator_preload:
        allocator_path = args.allocator_preload.resolve(strict=True)
        if not allocator_path.is_file():
            parser.error("--allocator-preload must be a regular shared-library file.")
        # LD_PRELOAD treats spaces and colons as separators, with no escaping.
        if any(character.isspace() for character in str(allocator_path)) or ":" in str(allocator_path):
            parser.error("--allocator-preload path cannot contain spaces, whitespace or colons.")
        child_environment["LD_PRELOAD"] = str(allocator_path)
        allocator.update(mode="explicit_child_preload", path=str(allocator_path),
                         sha256=hashlib.sha256(allocator_path.read_bytes()).hexdigest())
    output = args.out.resolve()
    output.mkdir(parents=True, exist_ok=False)
    if args.settings:
        settings = args.settings.resolve(strict=True)
        if not settings.is_file():
            parser.error("--settings must be a regular file.")
    else:
        settings = output / "empty-settings.ini"
        settings.write_text("", encoding="utf-8")

    command = [str(executable), "--no-progress", "--use-settings", str(settings), "--", str(model)]
    model_stat = model.stat()
    evidence = {
        "schema_version": 1,
        "label": args.label,
        "started_utc": utc_now(),
        "command": command,
        "executable_sha256": hashlib.sha256(executable.read_bytes()).hexdigest(),
        "input": {"path": str(model), "size_bytes": model_stat.st_size,
                  "mtime_ns": model_stat.st_mtime_ns, "sha256": None},
        "settings_sha256": hashlib.sha256(settings.read_bytes()).hexdigest(),
        "environment": {key: child_environment.get(key) for key in
                        ("MMGT_OPT", "MMGT_CLEAR", "LD_PRELOAD", "LD_LIBRARY_PATH", "OMP_NUM_THREADS")},
        "allocator_preload": allocator,
        "logical_cpu_count": os.cpu_count(),
        "scope": "conventional_cli_import_without_mesh_export_or_gui",
        "marker_boundary": "process_launch_to_Imported_line_observed_at_output_pipe",
        "limitations": [
            "No GUI first frame, GUI ready, interaction, mesh or progressive-preview endpoint is measured.",
            "The Imported observation includes startup and output delivery; it is not an internal timer.",
            "Process exit is observed by polling and includes cleanup plus up to one sample interval of detection delay.",
            "CPU and kernel peak RSS cover the whole process; they do not include the observer.",
            "No operating-system file cache is flushed. Do not label these runs cold disk reads.",
            "MMGT environment values do not identify the compiled OCCT allocator implementation.",
            "Allocator preload is an explicit child-only factor; compare runs with the same library hash.",
            "The input model is read in place; only diagnostics and resource samples are written."
        ],
        "sample_interval_ms": args.sample_ms,
        "timeout_seconds": args.timeout_seconds,
        "rss_limit_bytes": args.max_rss_mib * 1024 * 1024 if args.max_rss_mib else None,
        "imported_observed_ms": None,
        "process_exit_ms": None,
        "exit_code": None,
        "stop_reason": None,
        "cpu_ms": None,
        "peak_rss_bytes": None,
        "success": False,
    }
    write_json(output / "metadata.json", evidence)
    start = time.perf_counter()
    process = subprocess.Popen(command, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                               start_new_session=True, env=child_environment)
    marker = {"elapsed_ms": None}

    def copy_output():
        with (output / "app-output.log").open("w", encoding="utf-8") as log:
            for raw_line in iter(process.stdout.readline, b""):
                observed_ms = (time.perf_counter() - start) * 1000
                line = raw_line.decode("utf-8", errors="replace")
                log.write(line)
                log.flush()
                if marker["elapsed_ms"] is None and re.fullmatch(r'INFO:\s*"?Imported"?\s*', line.strip()):
                    marker["elapsed_ms"] = observed_ms

    output_thread = threading.Thread(target=copy_output, daemon=True)
    output_thread.start()
    stop_started = None
    usage = None
    status = None
    try:
        with (output / "process-samples.jsonl").open("w", encoding="utf-8") as samples:
            while True:
                waited_pid, status, usage = os.wait4(process.pid, os.WNOHANG)
                elapsed_ms = (time.perf_counter() - start) * 1000
                if waited_pid:
                    break
                sample = read_process_sample(process.pid, elapsed_ms)
                samples.write(json.dumps(sample) + "\n")
                samples.flush()
                if stop_started is None:
                    if elapsed_ms >= args.timeout_seconds * 1000:
                        evidence["stop_reason"] = "timeout"
                    elif evidence["rss_limit_bytes"] and sample["rss_bytes"] is not None and \
                            sample["rss_bytes"] > evidence["rss_limit_bytes"]:
                        evidence["stop_reason"] = "rss_limit"
                    if evidence["stop_reason"]:
                        stop_started = time.perf_counter()
                        try:
                            os.killpg(process.pid, signal.SIGTERM)
                        except ProcessLookupError:
                            pass
                elif time.perf_counter() - stop_started >= 5:
                    try:
                        os.killpg(process.pid, signal.SIGKILL)
                    except ProcessLookupError:
                        pass
                time.sleep(args.sample_ms / 1000)
    except KeyboardInterrupt:
        evidence["stop_reason"] = "observer_interrupted"
        try:
            os.killpg(process.pid, signal.SIGTERM)
        except ProcessLookupError:
            pass
        _, status, usage = os.wait4(process.pid, 0)
    process.returncode = os.waitstatus_to_exitcode(status)
    evidence["process_exit_ms"] = (time.perf_counter() - start) * 1000
    output_thread.join(timeout=5)
    if not output_thread.is_alive():
        process.stdout.close()
    evidence["imported_observed_ms"] = marker["elapsed_ms"]
    evidence["exit_code"] = process.returncode
    evidence["cpu_ms"] = (usage.ru_utime + usage.ru_stime) * 1000
    evidence["peak_rss_bytes"] = usage.ru_maxrss * 1024
    evidence["success"] = process.returncode == 0 and marker["elapsed_ms"] is not None and not evidence["stop_reason"]
    evidence["completed_utc"] = utc_now()
    write_json(output / "result.json", evidence)
    # Keep private source paths and model contents out of the summary output.
    print(json.dumps({key: evidence[key] for key in
                      ("label", "scope", "success", "stop_reason", "exit_code",
                       "imported_observed_ms", "process_exit_ms", "cpu_ms", "peak_rss_bytes")}))
    return 0 if evidence["success"] else 1


if __name__ == "__main__":
    sys.exit(main())
