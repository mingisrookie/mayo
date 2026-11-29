#!/usr/bin/env python3
"""Launch one private Linux GUI benchmark under a common process sampler.

Run this from the native desktop's terminal. It does not create a display,
automate input, copy the STEP file, or infer unsupported official metrics.
"""

import argparse
import hashlib
import importlib.util
import json
import os
from pathlib import Path
import signal
import subprocess
import sys
import time

helper_spec = importlib.util.spec_from_file_location(
    "mayo_process_helpers", Path(__file__).with_name("benchmark-import-process.py"))
helpers = importlib.util.module_from_spec(helper_spec)
helper_spec.loader.exec_module(helpers)


def available_memory():
    try:
        for line in Path("/proc/meminfo").read_text().splitlines():
            if line.startswith("MemAvailable:"):
                return int(line.split()[1]) * 1024
    except (OSError, ValueError):
        pass
    return None


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--exe", type=Path, required=True)
    parser.add_argument("--file", type=Path, required=True)
    parser.add_argument("--out", type=Path, required=True, help="New private output directory")
    parser.add_argument("--label", required=True)
    parser.add_argument("--mode", choices=("official-observer", "custom", "original-package"), required=True)
    parser.add_argument("--backend", choices=("native", "opengl"), default="native")
    parser.add_argument("--geometry", default="1200x900+0+0")
    parser.add_argument("--allocator-preload", type=Path)
    parser.add_argument("--timing-shim", type=Path,
                        help="Optional private OCCT timing interposer; never bundled or enabled by default")
    parser.add_argument("--settings-template", type=Path)
    parser.add_argument("--preview-cache-dir", type=Path, help="Explicit warm-cache path; default creates a new empty cache")
    parser.add_argument("--embedded-runtime", action="store_true", help="Clear source-build Qt/OCCT library overrides for an AppImage")
    parser.add_argument("--quit-after-ready", action="store_true", help="For fixture runs; default keeps the GUI available for real input")
    parser.add_argument("--trace-interaction", action="store_true", help="Custom builds only; retain actual input/render trace")
    parser.add_argument("--sample-ms", type=float, default=500)
    parser.add_argument("--timeout-seconds", type=float, default=3600)
    parser.add_argument("--max-rss-gib", type=float, default=8.8)
    parser.add_argument("--min-available-mib", type=float, default=384)
    args = parser.parse_args()
    if sys.platform != "linux" or not hasattr(os, "wait4"):
        parser.error("This sampler requires Linux /proc and wait4.")
    if not os.getenv("DISPLAY"):
        parser.error("Run from the native desktop terminal with DISPLAY set.")
    if min(args.sample_ms, args.timeout_seconds, args.max_rss_gib, args.min_available_mib) <= 0:
        parser.error("Sampling and resource limits must be positive.")
    if args.mode == "original-package" and args.quit_after_ready:
        parser.error("The original official package has no automatic ready/quit endpoint.")
    if args.trace_interaction and args.mode != "custom":
        parser.error("No interaction trace is claimed for the original official application.")
    executable = args.exe.resolve(strict=True)
    model = args.file.resolve(strict=True)
    if not executable.is_file() or not os.access(executable, os.X_OK) or not model.is_file():
        parser.error("Executable and model must be regular files; executable must be runnable.")
    output = args.out.resolve()
    output.mkdir(parents=True, exist_ok=False)
    env = os.environ.copy()
    inherited_preload = env.pop("LD_PRELOAD", None)
    allocator = {"mode": "no_child_preload", "path": None, "sha256": None,
                 "parent_ld_preload": inherited_preload}
    if args.allocator_preload:
        library = args.allocator_preload.resolve(strict=True)
        if not library.is_file() or ":" in str(library) or any(c.isspace() for c in str(library)):
            parser.error("Allocator must be a shared-library file with no LD_PRELOAD separator characters.")
        env["LD_PRELOAD"] = str(library)
        allocator.update(mode="explicit_child_preload", path=str(library),
                         sha256=hashlib.sha256(library.read_bytes()).hexdigest())
    env.pop("MAYO_OCCT_TIMING_FILE", None)
    env.pop("MAYO_OCCT_TIMING_FLUSH_MS", None)
    timing_shim = None
    if args.timing_shim:
        shim = args.timing_shim.resolve(strict=True)
        if not shim.is_file() or ":" in str(shim) or any(c.isspace() for c in str(shim)):
            parser.error("Timing shim must be a shared-library file with no LD_PRELOAD separator characters.")
        env["LD_PRELOAD"] = str(shim) + (":" + env["LD_PRELOAD"] if env.get("LD_PRELOAD") else "")
        env["MAYO_OCCT_TIMING_FILE"] = str(output / "occt-call-timing.json")
        env["MAYO_OCCT_TIMING_FLUSH_MS"] = "5000"
        timing_shim = {"path": str(shim), "sha256": hashlib.sha256(shim.read_bytes()).hexdigest(),
                       "report_path": env["MAYO_OCCT_TIMING_FILE"], "flush_ms": 5000,
                       "boundary": "Completed calls only; periodic flush occurs at a target call return. In-flight calls are absent.",
                       "overlap": "Inclusive nested and cross-thread function durations overlap and must not be summed."}
    if args.embedded_runtime:
        for key in list(env):
            if key in ("LD_LIBRARY_PATH", "QT_PLUGIN_PATH", "QT_QPA_PLATFORM_PLUGIN_PATH", "QML2_IMPORT_PATH") or key.startswith("CSF_"):
                env.pop(key, None)
    for key in ("MAYO_LOADING_REPORT", "MAYO_QUIT_AFTER_LOAD", "MAYO_BENCHMARK_REPORT", "MAYO_BENCHMARK_QUIT",
                "MAYO_INTERACTION_TRACE_FILE", "MAYO_PREVIEW_CACHE_DIR", "MAYO_PREVIEW_CACHE", "MAYO_PREVIEW_WORKERS",
                "MAYO_PROGRESSIVE_LOADING", "MAYO_STEP_GEOMETRY_PREVIEW"):
        env.pop(key, None)
    env.update(QT_QPA_PLATFORM="xcb", QT_SCALE_FACTOR="1", LC_ALL="C.UTF-8")
    for key, folder in (("XDG_CONFIG_HOME", "config"), ("XDG_CACHE_HOME", "cache"),
                        ("XDG_DATA_HOME", "data"), ("XDG_STATE_HOME", "state")):
        location = output / folder
        location.mkdir()
        env[key] = str(location)
    settings = output / "config/Fougue/Mayo.conf"
    settings.parent.mkdir()
    template = args.settings_template.read_text(encoding="utf-8") if args.settings_template else ""
    # QSettings loads this option before it later reads the --settings argument.
    # Put the same backend choice in the isolated default settings as well.
    if "forceOpenGlFallbackWidget" in template:
        parser.error("Leave forceOpenGlFallbackWidget out of the template; --backend controls it consistently.")
    settings.write_text(template + "\n[application]\nforceOpenGlFallbackWidget="
                        + ("true" if args.backend == "native" else "false") + "\n", encoding="utf-8")
    report_path = output / "loading.json"
    command = [str(executable), "-geometry", args.geometry, "--settings", str(settings),
               "--log-file", str(output / "qt.log")]
    if args.mode == "official-observer":
        env["MAYO_BENCHMARK_REPORT"] = str(report_path)
        if args.quit_after_ready:
            env["MAYO_BENCHMARK_QUIT"] = "1"
    elif args.mode == "custom":
        command += ["--loading-report", str(report_path)]
        if args.quit_after_ready:
            command += ["--quit-after-load"]
        cache = args.preview_cache_dir.resolve() if args.preview_cache_dir else output / "preview-cache"
        cache.mkdir(parents=True, exist_ok=True)
        env["MAYO_PREVIEW_CACHE_DIR"] = str(cache)
        if args.trace_interaction:
            env["MAYO_INTERACTION_TRACE_FILE"] = str(output / "interaction.jsonl")
    command += ["--", str(model)]
    stat = model.stat()
    metadata = {
        "schema_version": 1, "label": args.label, "mode": args.mode,
        "scope": "Linux native GUI; not Windows same-machine timing",
        "started_utc": helpers.utc_now(), "command": command,
        "executable_sha256": hashlib.sha256(executable.read_bytes()).hexdigest(),
        "source_model": {"path": str(model), "size_bytes": stat.st_size, "mtime_ns": stat.st_mtime_ns},
        "settings_sha256": hashlib.sha256(settings.read_bytes()).hexdigest(),
        "requested_backend": args.backend, "requested_geometry": args.geometry,
        "allocator_preload": allocator, "interaction_trace_enabled": args.trace_interaction,
        "occt_timing_shim": timing_shim,
        "sample_interval_ms": args.sample_ms, "rss_limit_bytes": args.max_rss_gib * 1024**3,
        "available_limit_bytes": args.min_available_mib * 1024**2,
        "preview_cache_policy": "explicit_existing_path" if args.preview_cache_dir else "new_empty_directory",
        "environment": {key: env.get(key) for key in ("DISPLAY", "QT_QPA_PLATFORM", "QT_SCALE_FACTOR", "LD_LIBRARY_PATH",
                                                       "LD_PRELOAD", "MMGT_OPT", "MMGT_CLEAR", "XDG_CONFIG_HOME", "MAYO_PREVIEW_CACHE_DIR",
                                                       "MAYO_OCCT_TIMING_FILE", "MAYO_OCCT_TIMING_FLUSH_MS")},
        "endpoint_note": "Use only each report's documented boundary. Original packages have no internal ready report; missing data remains unavailable.",
    }
    helpers.write_json(output / "metadata.json", metadata)
    start = time.perf_counter()
    stop_reason = None
    stop_at = None
    first_report_seen_ms = None
    loading = None
    with (output / "app-output.log").open("w", encoding="utf-8") as log, \
            (output / "process-samples.jsonl").open("w", encoding="utf-8") as samples:
        process = subprocess.Popen(command, stdout=log, stderr=subprocess.STDOUT,
                                   env=env, start_new_session=True)
        (output / "process.pid").write_text(str(process.pid) + "\n")
        print(json.dumps({"event": "started", "label": args.label, "pid": process.pid}), flush=True)
        while True:
            waited, status, usage = os.wait4(process.pid, os.WNOHANG)
            elapsed = (time.perf_counter() - start) * 1000
            if waited:
                break
            sample = helpers.read_process_sample(process.pid, elapsed)
            sample["system_available_bytes"] = available_memory()
            samples.write(json.dumps(sample) + "\n")
            samples.flush()
            try:
                loading = json.loads(report_path.read_text(encoding="utf-8"))
                if loading.get("status") == "complete" and first_report_seen_ms is None:
                    first_report_seen_ms = elapsed
                    print(json.dumps({"event": "ready_report_observed", "label": args.label,
                                      "process_elapsed_ms": elapsed}), flush=True)
            except (OSError, ValueError):
                pass
            if stop_at is None:
                if elapsed >= args.timeout_seconds * 1000:
                    stop_reason = "timeout"
                elif sample["rss_bytes"] is not None and sample["rss_bytes"] > metadata["rss_limit_bytes"]:
                    stop_reason = "process_rss_limit"
                elif sample["system_available_bytes"] is not None and sample["system_available_bytes"] < metadata["available_limit_bytes"]:
                    stop_reason = "system_available_limit"
                if stop_reason:
                    stop_at = time.perf_counter()
                    print(json.dumps({"event": "stopping", "reason": stop_reason}), flush=True)
                    try:
                        os.killpg(process.pid, signal.SIGTERM)
                    except ProcessLookupError:
                        pass
            elif time.perf_counter() - stop_at >= 5:
                try:
                    os.killpg(process.pid, signal.SIGKILL)
                except ProcessLookupError:
                    pass
            time.sleep(args.sample_ms / 1000)
        process.returncode = os.waitstatus_to_exitcode(status)
    try:
        loading = json.loads(report_path.read_text(encoding="utf-8"))
    except (OSError, ValueError):
        pass
    result = {
        "label": args.label, "mode": args.mode, "scope": metadata["scope"],
        "completed_utc": helpers.utc_now(), "exit_code": process.returncode, "stop_reason": stop_reason,
        "process_exit_observed_ms": (time.perf_counter() - start) * 1000,
        "whole_process_cpu_ms": (usage.ru_utime + usage.ru_stime) * 1000,
        "whole_process_peak_rss_bytes": usage.ru_maxrss * 1024,
        "ready_report_observed_ms": first_report_seen_ms, "loading": loading,
        "resource_boundary": "whole-process counters include any interaction and cleanup; ready report counters have their own boundary",
        "internal_ready_available": loading is not None and loading.get("status") == "complete",
    }
    helpers.write_json(output / "result.json", result)
    print(json.dumps({key: result[key] for key in ("label", "exit_code", "stop_reason", "internal_ready_available")}), flush=True)
    if stop_reason or process.returncode != 0:
        return 1
    return 0 if args.mode == "original-package" or result["internal_ready_available"] else 1


if __name__ == "__main__":
    sys.exit(main())
