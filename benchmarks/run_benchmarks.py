#!/usr/bin/env python3
"""Reproducible, non-gating Rolang versus C++ benchmark suite."""

import argparse
import errno
import json
import os
import platform
import shutil
import statistics
import subprocess
import tempfile
import time
from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
COMPILER = ROOT / "build" / "rolang"
ENGINE_BENCHMARK = ROOT / "build" / "engine_benchmark"
WORKLOADS = (
    {
        "name": "sum_loop",
        "source": ROOT / "benchmarks" / "workloads" / "sum_loop.rol",
        "cpp": ROOT / "benchmarks" / "workloads" / "sum_loop.cpp",
        "argument": "50000",
        "expected": "1249975000",
    },
    {
        "name": "fibonacci",
        "source": ROOT / "benchmarks" / "workloads" / "fibonacci.rol",
        "cpp": ROOT / "benchmarks" / "workloads" / "fibonacci.cpp",
        "argument": "20",
        "expected": "6765",
    },
)
CPP_FLAGS = [
    "-std=c++17",
    "-O2",
    "-Wall",
    "-Wextra",
    "-Wpedantic",
]


def checked_run(command, *, expected_output=None, expected_status=0, **kwargs):
    result = subprocess.run(
        command, text=True, capture_output=True, check=False, **kwargs
    )
    if result.returncode != expected_status:
        raise RuntimeError(
            f"command failed ({result.returncode}): {command}\n"
            f"stdout: {result.stdout}\nstderr: {result.stderr}"
        )
    if expected_output is not None and result.stdout != expected_output:
        raise RuntimeError(
            f"unexpected output from {command}: {result.stdout!r}; "
            f"expected {expected_output!r}"
        )
    return result


def timed_samples(command_for_sample, warmups, runs):
    for index in range(warmups):
        command, expected_output, expected_status = command_for_sample(index)
        checked_run(
            command,
            expected_output=expected_output,
            expected_status=expected_status,
        )

    samples_ms = []
    last_command = None
    for index in range(runs):
        command, expected_output, expected_status = command_for_sample(
            warmups + index
        )
        start = time.perf_counter_ns()
        checked_run(
            command,
            expected_output=expected_output,
            expected_status=expected_status,
        )
        samples_ms.append((time.perf_counter_ns() - start) / 1_000_000)
        last_command = command
    return samples_ms, last_command


def summary(samples, unit):
    quartiles = statistics.quantiles(samples, n=4, method="inclusive")
    return {
        "unit": unit,
        "median": statistics.median(samples),
        "min": min(samples),
        "max": max(samples),
        "iqr": quartiles[2] - quartiles[0],
        "samples": samples,
    }


def compiler_configuration():
    result = checked_run(["make", "-s", "benchmark-config"])
    return dict(line.split("=", 1) for line in result.stdout.splitlines())


def version_line(command):
    result = checked_run(command, expected_status=0)
    return result.stdout.splitlines()[0] if result.stdout else ""


def peak_rss_kib(command, expected_output):
    if not hasattr(os, "wait4") or platform.system() != "Linux":
        return None
    with tempfile.TemporaryFile() as stdout_file, tempfile.TemporaryFile() as stderr_file:
        child = os.fork()
        if child == 0:
            try:
                os.dup2(stdout_file.fileno(), 1)
                os.dup2(stderr_file.fileno(), 2)
                os.execvpe(str(command[0]), list(map(str, command)), os.environ)
            except OSError as error:
                os.write(2, (str(error) + "\n").encode("utf-8"))
                os._exit(127)

        while True:
            try:
                _, status, usage = os.wait4(child, 0)
                break
            except OSError as error:
                if error.errno != errno.EINTR:
                    raise

        stdout_file.seek(0)
        actual_output = stdout_file.read().decode("utf-8")
        stderr_file.seek(0)
        actual_error = stderr_file.read().decode("utf-8")
        exit_code = os.waitstatus_to_exitcode(status)
        if exit_code != 0 or actual_output != expected_output:
            raise RuntimeError(
                f"RSS measurement failed for {command} "
                f"(exit {exit_code}): {actual_error}"
            )
        return usage.ru_maxrss


def summarize_internal(samples_by_name):
    return {
        name: summary(samples, "microseconds")
        for name, samples in samples_by_name.items()
    }


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--runs", type=int, default=7,
                        help="timed repetitions per measurement (default: 7)")
    parser.add_argument("--warmups", type=int, default=1,
                        help="untimed external-process warmups (default: 1)")
    parser.add_argument("--json-out", type=Path,
                        help="also save the full report as JSON")
    arguments = parser.parse_args()
    if arguments.runs < 3 or arguments.warmups < 0:
        parser.error("--runs must be at least 3 and --warmups cannot be negative")
    if not COMPILER.is_file() or not ENGINE_BENCHMARK.is_file():
        parser.error("build the compiler and benchmark harness first with `make benchmark`")
    if shutil.which("g++") is None:
        parser.error("g++ is required for the C++ comparison")

    config = compiler_configuration()
    startup, _ = timed_samples(
        lambda _: ([str(COMPILER)], None, 2),
        arguments.warmups,
        arguments.runs,
    )
    report = {
        "metadata": {
            "platform": platform.platform(),
            "machine": platform.machine(),
            "processor": platform.processor() or "unreported",
            "logical_cpus": os.cpu_count(),
            "rolang_compiler": str(COMPILER),
            "build_configuration": config,
            "gcc_version": version_line(["g++", "--version"]),
            "assembler_version": version_line(["as", "--version"]),
            "linker_version": version_line(["ld", "--version"]),
            "native_flags": "g++ -std=c++17 -O2 (build-native)",
            "cpp_flags": "g++ " + " ".join(CPP_FLAGS),
            "runs": arguments.runs,
            "warmups": arguments.warmups,
            "memory_tool": "Linux wait4 ru_maxrss (peak RSS KiB)"
            if hasattr(os, "wait4") and platform.system() == "Linux"
            else "unavailable",
        },
        "compiler_startup": summary(startup, "milliseconds"),
        "workloads": {},
    }

    with tempfile.TemporaryDirectory(prefix="rolang-bench-") as directory:
        temp_root = Path(directory)
        for workload in WORKLOADS:
            name = workload["name"]
            source = workload["source"]
            expected_line = workload["expected"] + "\n"
            workload_dir = temp_root / name
            workload_dir.mkdir()
            measurements = {}

            engine_result = checked_run(
                [
                    str(ENGINE_BENCHMARK),
                    str(source),
                    workload["expected"],
                    str(arguments.runs),
                ],
                timeout=300,
            )
            measurements["in_process_engines"] = summarize_internal(
                json.loads(engine_result.stdout)
            )

            def bytecode_compile(index):
                return (
                    [
                        str(COMPILER), "compile", str(source), "-o",
                        str(workload_dir / f"program-{index}.rbc"),
                    ],
                    None,
                    0,
                )

            compile_cli, _ = timed_samples(
                bytecode_compile, arguments.warmups, arguments.runs
            )
            measurements["rolang_bytecode_compile_cli"] = summary(
                compile_cli, "milliseconds"
            )

            for optimize in (False, True):
                suffix = "optimized" if optimize else "unoptimized"
                option = ["--opt"] if optimize else []

                def ir_prepare(index):
                    return (
                        [str(COMPILER), "ir", str(source), *option],
                        None,
                        0,
                    )

                ir_samples, _ = timed_samples(
                    ir_prepare, arguments.warmups, arguments.runs
                )
                measurements[f"rolang_{suffix}_ir_prepare_cli"] = summary(
                    ir_samples, "milliseconds"
                )

                executable_prefix = workload_dir / f"native-{suffix}"

                def native_build(index):
                    output = executable_prefix.with_name(
                        f"{executable_prefix.name}-{index}"
                    )
                    return (
                        [
                            str(COMPILER), "build-native", str(source),
                            "-o", str(output), *option,
                        ],
                        None,
                        0,
                    )

                native_build_samples, native_build_command = timed_samples(
                    native_build, arguments.warmups, arguments.runs
                )
                native_executable = Path(native_build_command[
                    native_build_command.index("-o") + 1
                ])
                measurements[f"rolang_{suffix}_native_build_cli"] = summary(
                    native_build_samples, "milliseconds"
                )

                def run_native(_):
                    return ([str(native_executable)], expected_line, 0)

                native_run_samples, _ = timed_samples(
                    run_native, arguments.warmups, arguments.runs
                )
                measurements[f"rolang_{suffix}_native_execution"] = summary(
                    native_run_samples, "milliseconds"
                )
                measurements[f"rolang_{suffix}_native_peak_rss"] = {
                    "unit": "kibibytes",
                    "value": peak_rss_kib(
                        [native_executable], expected_line
                    ),
                }

            for metric_name, command in (
                ("rolang_vm_peak_rss", [COMPILER, "run", source]),
                ("rolang_direct_ir_peak_rss", [COMPILER, "run-ir", source]),
                ("rolang_ir_bytecode_vm_peak_rss",
                 [COMPILER, "run-ir-vm", source]),
            ):
                measurements[metric_name] = {
                    "unit": "kibibytes",
                    "value": peak_rss_kib(command, expected_line),
                }

            cpp_executable = workload_dir / "cpp-program"

            def cpp_compile(index):
                output = workload_dir / f"cpp-program-{index}"
                return (
                    [
                        "g++", *CPP_FLAGS, str(workload["cpp"]), "-o",
                        str(output),
                    ],
                    None,
                    0,
                )

            cpp_compile_samples, cpp_compile_command = timed_samples(
                cpp_compile, arguments.warmups, arguments.runs
            )
            cpp_executable = Path(cpp_compile_command[
                cpp_compile_command.index("-o") + 1
            ])
            measurements["cpp_compile"] = summary(
                cpp_compile_samples, "milliseconds"
            )

            def run_cpp(_):
                return (
                    [str(cpp_executable), workload["argument"]],
                    expected_line,
                    0,
                )

            cpp_run_samples, _ = timed_samples(
                run_cpp, arguments.warmups, arguments.runs
            )
            measurements["cpp_execution"] = summary(
                cpp_run_samples, "milliseconds"
            )
            measurements["cpp_peak_rss"] = {
                "unit": "kibibytes",
                "value": peak_rss_kib(
                    [cpp_executable, workload["argument"]], expected_line
                ),
            }

            report["workloads"][name] = {
                "source": str(source.relative_to(ROOT)),
                "equivalent_cpp": str(workload["cpp"].relative_to(ROOT)),
                "expected_output": expected_line.rstrip("\n"),
                "measurements": measurements,
            }

    serialized = json.dumps(report, indent=2, sort_keys=True)
    if arguments.json_out:
        arguments.json_out.write_text(serialized + "\n", encoding="utf-8")
    print(serialized)
    print("\nExecution comparison (wall time, includes process startup):")
    print("| Workload | Rolang native | Rolang native --opt | C++ -O2 |")
    print("|---|---:|---:|---:|")
    for name, workload in report["workloads"].items():
        metrics = workload["measurements"]
        print(
            f"| {name} | "
            f"{metrics['rolang_unoptimized_native_execution']['median']:.3f} ms | "
            f"{metrics['rolang_optimized_native_execution']['median']:.3f} ms | "
            f"{metrics['cpp_execution']['median']:.3f} ms |"
        )


if __name__ == "__main__":
    main()
