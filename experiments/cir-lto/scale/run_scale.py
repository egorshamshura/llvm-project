#!/usr/bin/env python3
"""Stage 4.1 scale harness for the CIR cross-module/ThinLTO-like pipeline.

The harness runs real multi-TU C programs (MiBench by default) through the
same CIR pipeline as experiments/cir-lto/harness/run_experiment.py:

  CIR per TU -> per-TU summaries -> cross-module index -> devirtualization
  -> re-index -> import + inline -> re-index -> devirtualize again
  -> internalize -> CIR cleanup -> objects -> link

It compares the resulting executable with a conventional native -O2 build
(stdout/exit code, plus runtime and code-size metrics) and records enough
stage detail to triage pipeline failures on non-synthetic code.

Benchmark sources are treated as external inputs. All build products live
under --out, and executables run with that directory as their cwd.
"""

import argparse
import hashlib
import json
import os
import platform
import re
import shutil
import statistics
import subprocess
import sys
import time
from collections import Counter
from datetime import datetime, timezone

SCRIPT_DIR = os.path.dirname(os.path.abspath(__file__))
DEFAULT_BUILD_DIR = "/home/medicalwealth/llvm-project/build"
DEFAULT_PROGRAMS = os.path.join(SCRIPT_DIR, "programs.json")
DEFAULT_OUT = os.path.join(SCRIPT_DIR, "out", "latest")
DEFAULT_BENCH_DIR = "/home/medicalwealth/clangir-research/benchmarks/mibench"

CLOCK_TIME_RE = re.compile(
    r"Time:\s*[-+]?(?:\d+(?:\.\d*)?|\.\d+)(?:[eE][-+]?\d+)?\s*sec\.?"
)
BEST_WORST_RE = re.compile(r"(?m)^(?:Best|Worst)\s*>.*(?:\n|$)")
NUMBER_RE = re.compile(
    r"[-+]?(?:(?:\d+\.\d*|\.\d+)(?:[eE][-+]?\d+)?|\d+[eE][-+]?\d+)"
)
CIR_OP_RE = re.compile(
    r"^\s*(?:%[^=\n]+=\s*)?"
    r"(?:cir|cf|llvm|func|memref|scf|arith|builtin)\.[A-Za-z_]",
    re.MULTILINE,
)


def log(message):
    print("[scale] " + message, file=sys.stderr, flush=True)


def utc_now():
    return datetime.now(timezone.utc).replace(microsecond=0).isoformat()


def as_bytes(value):
    if value is None:
        return b""
    if isinstance(value, bytes):
        return value
    return value.encode("utf-8", "replace")


def decode(value, errors="replace"):
    return as_bytes(value).decode("utf-8", errors)


def decode_tail(value, limit=4000):
    text = decode(value)
    return text[-limit:]


def run_command(argv, cwd=None, timeout=None, capture=True, env=None,
                stdin_path=None):
    """Run a command and return bytes plus wall-clock time."""
    start = time.perf_counter()
    stdin_handle = None
    try:
        if stdin_path:
            stdin_handle = open(stdin_path, "rb")
            stdin = stdin_handle
        else:
            stdin = subprocess.DEVNULL
        if capture:
            proc = subprocess.run(
                argv,
                cwd=cwd,
                timeout=timeout,
                stdin=stdin,
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
                env=env,
            )
        else:
            proc = subprocess.run(
                argv,
                cwd=cwd,
                timeout=timeout,
                stdin=stdin,
                stdout=subprocess.DEVNULL,
                stderr=subprocess.DEVNULL,
                env=env,
            )
        return {
            "returncode": proc.returncode,
            "stdout": as_bytes(proc.stdout) if capture else b"",
            "stderr": as_bytes(proc.stderr) if capture else b"",
            "seconds": time.perf_counter() - start,
            "timed_out": False,
            "command": list(argv),
        }
    except subprocess.TimeoutExpired as exc:
        return {
            "returncode": 124,
            "stdout": as_bytes(exc.stdout),
            "stderr": as_bytes(exc.stderr),
            "seconds": time.perf_counter() - start,
            "timed_out": True,
            "command": list(argv),
        }
    except OSError as exc:
        return {
            "returncode": 127,
            "stdout": b"",
            "stderr": str(exc).encode("utf-8", "replace"),
            "seconds": time.perf_counter() - start,
            "timed_out": False,
            "command": list(argv),
        }
    finally:
        if stdin_handle is not None:
            stdin_handle.close()


def stage_from(result):
    return {
        "returncode": result.get("returncode", 127),
        "seconds": round(result.get("seconds", 0.0), 4),
        "timed_out": bool(result.get("timed_out")),
        "command": result.get("command", []),
        "stdout_tail": decode_tail(result.get("stdout", b"")),
        "stderr_tail": decode_tail(result.get("stderr", b"")),
    }


def read_json(path):
    try:
        with open(path, "r", encoding="utf-8") as stream:
            return json.load(stream)
    except (OSError, ValueError):
        return None


def write_json(path, value):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, "w", encoding="utf-8") as stream:
        json.dump(value, stream, indent=2, sort_keys=False)
        stream.write("\n")


def write_bytes(path, value):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, "wb") as stream:
        stream.write(as_bytes(value))


def sha256_bytes(value):
    return hashlib.sha256(as_bytes(value)).hexdigest()


def sha256_file(path):
    digest = hashlib.sha256()
    with open(path, "rb") as stream:
        for chunk in iter(lambda: stream.read(1024 * 1024), b""):
            digest.update(chunk)
    return digest.hexdigest()


def file_exists(path):
    return bool(path) and os.path.exists(path)


def all_present(mapping, labels):
    return all(file_exists(mapping.get(label)) for label in labels)


def add_failure(bucket, stage_name, label, result, extra=None):
    entry = {
        "stage": stage_name,
        "module": label,
        "returncode": result.get("returncode", 127),
        "seconds": round(result.get("seconds", 0.0), 4),
        "timed_out": bool(result.get("timed_out")),
        "stderr_tail": decode_tail(result.get("stderr", b""), 1200),
    }
    if extra:
        entry.update(extra)
    bucket.append(entry)


def discover_system_includes(resource_dir):
    candidates = [
        os.path.join(resource_dir, "include"),
        "/usr/local/include",
    ]
    multiarch = sorted(
        path
        for path in (
            os.path.join("/usr/include", name)
            for name in os.listdir("/usr/include")
            if name.endswith("-linux-gnu")
        )
        if os.path.isdir(path)
    )
    candidates.extend(multiarch)
    candidates.append("/usr/include")
    seen = set()
    result = []
    for path in candidates:
        real = os.path.realpath(path)
        if os.path.isdir(path) and real not in seen:
            seen.add(real)
            result.append(path)
    return result


def discover_target_flags(clang, triple, env):
    """Ask the driver for the default target CPU/tune and PIE codegen flags."""
    command = [clang, "-###", "-O2", "-c", "-x", "c", os.devnull]
    if triple:
        command.insert(2, "--target=%s" % triple)
    result = run_command(command, env=env)
    text = decode(result.get("stderr", b""))
    tokens = re.findall(r'"([^"]*)"', text)
    flags = []
    for option in (
        "-target-cpu",
        "-tune-cpu",
        "-mrelocation-model",
        "-pic-level",
    ):
        if option in tokens:
            index = tokens.index(option)
            if index + 1 < len(tokens):
                flags.extend([option, tokens[index + 1]])
    if "-pic-is-pie" in tokens:
        flags.append("-pic-is-pie")
    for flag in (
        "-fmath-errno",
        "-ffp-contract=on",
        "-vectorize-loops",
        "-vectorize-slp",
        "-faddrsig",
    ):
        if flag in tokens:
            flags.append(flag)
    for token in tokens:
        if token.startswith("-fgnuc-version="):
            flags.append(token)
            break
    return flags


def normalize_text(text, rules):
    for rule in rules:
        if rule == "clock_time":
            text = CLOCK_TIME_RE.sub("Time: <elapsed> sec.", text)
        elif rule == "best_worst":
            text = BEST_WORST_RE.sub("", text)
        else:
            raise ValueError("unknown normalization rule: %s" % rule)
    return text


def first_text_diff(lhs, rhs):
    limit = min(len(lhs), len(rhs))
    for index in range(limit):
        if lhs[index] != rhs[index]:
            start = max(0, index - 80)
            return {
                "offset": index,
                "line": lhs.count("\n", 0, index) + 1,
                "lhs": lhs[start : index + 120],
                "rhs": rhs[start : index + 120],
            }
    if len(lhs) != len(rhs):
        return {
            "offset": limit,
            "line": lhs.count("\n", 0, limit) + 1,
            "lhs": lhs[max(0, limit - 80) : limit + 80],
            "rhs": rhs[max(0, limit - 80) : limit + 80],
        }
    return None


def split_numeric(text):
    segments = []
    numbers = []
    position = 0
    for match in NUMBER_RE.finditer(text):
        segments.append(text[position : match.start()])
        numbers.append(float(match.group(0)))
        position = match.end()
    segments.append(text[position:])
    return segments, numbers


def numeric_compare(lhs, rhs, abs_tol, rel_tol):
    lhs_segments, lhs_numbers = split_numeric(lhs)
    rhs_segments, rhs_numbers = split_numeric(rhs)
    details = {
        "numeric_tokens": len(lhs_numbers),
        "max_abs_diff": 0.0,
        "max_rel_diff": 0.0,
        "outside_tolerance": 0,
        "examples": [],
    }
    if lhs_segments != rhs_segments:
        for index, (left, right) in enumerate(
            zip(lhs_segments, rhs_segments)
        ):
            if left != right:
                details["segment_mismatch"] = {
                    "index": index,
                    "lhs": left[-160:],
                    "rhs": right[-160:],
                }
                break
        else:
            details["segment_mismatch"] = {
                "index": min(len(lhs_segments), len(rhs_segments)),
                "lhs": "<different segment count>",
                "rhs": "<different segment count>",
            }
        return False, details
    if len(lhs_numbers) != len(rhs_numbers):
        details["number_count_mismatch"] = [
            len(lhs_numbers),
            len(rhs_numbers),
        ]
        return False, details
    for index, (left, right) in enumerate(zip(lhs_numbers, rhs_numbers)):
        if left != left or right != right:  # NaN
            if left != left and right != right:
                continue
            details["outside_tolerance"] += 1
            if len(details["examples"]) < 5:
                details["examples"].append(
                    {"token": index, "lhs": left, "rhs": right}
                )
            continue
        abs_diff = abs(left - right)
        scale = max(abs(left), abs(right), 1e-300)
        rel_diff = abs_diff / scale
        details["max_abs_diff"] = max(details["max_abs_diff"], abs_diff)
        details["max_rel_diff"] = max(details["max_rel_diff"], rel_diff)
        if abs_diff > abs_tol + rel_tol * max(abs(left), abs(right)):
            details["outside_tolerance"] += 1
            if len(details["examples"]) < 5:
                details["examples"].append(
                    {
                        "token": index,
                        "lhs": left,
                        "rhs": right,
                        "abs_diff": abs_diff,
                        "rel_diff": rel_diff,
                    }
                )
    return details["outside_tolerance"] == 0, details


def compare_texts(baseline_text, optimized_text, compare_config):
    mode = (compare_config or {}).get("mode", "exact")
    baseline_hash = sha256_bytes(baseline_text.encode("utf-8"))
    optimized_hash = sha256_bytes(optimized_text.encode("utf-8"))
    result = {
        "mode": mode,
        "baseline_sha256": baseline_hash,
        "optimized_sha256": optimized_hash,
        "raw_equal": baseline_text == optimized_text,
        "normalized_equal": baseline_text == optimized_text,
        "match": False,
    }
    if mode == "exact":
        result["match"] = baseline_text == optimized_text
        if not result["match"]:
            result["first_diff"] = first_text_diff(
                baseline_text, optimized_text
            )
        return result
    if mode == "numeric":
        match, details = numeric_compare(
            baseline_text,
            optimized_text,
            float(compare_config.get("abs_tol", 1e-6)),
            float(compare_config.get("rel_tol", 1e-5)),
        )
        result["match"] = match
        result["numeric"] = details
        return result
    raise ValueError("unknown compare mode: %s" % mode)


def compare_bytes(baseline_data, optimized_data):
    match = baseline_data == optimized_data
    result = {
        "mode": "bytes",
        "match": match,
        "raw_equal": match,
        "baseline_sha256": sha256_bytes(baseline_data),
        "optimized_sha256": sha256_bytes(optimized_data),
        "baseline_bytes": len(baseline_data),
        "optimized_bytes": len(optimized_data),
    }
    if not match:
        limit = min(len(baseline_data), len(optimized_data))
        offset = limit
        for index in range(limit):
            if baseline_data[index] != optimized_data[index]:
                offset = index
                break
        result["first_diff_offset"] = offset
        result["baseline_window"] = baseline_data[
            max(0, offset - 16) : offset + 32
        ].hex()
        result["optimized_window"] = optimized_data[
            max(0, offset - 16) : offset + 32
        ].hex()
    return result


def write_generated_input(path, config):
    """Write a deterministic compressible text input for file/stdin workloads."""
    size = int(config.get("size", 0))
    seed = int(config.get("seed", 1)) & 0xFFFFFFFF
    if size <= 0:
        raise ValueError("generate_input.size must be positive")
    ensure_directory(os.path.dirname(path))
    state = seed
    line_number = 0
    written = 0
    with open(path, "wb") as stream:
        while written < size:
            state = (1664525 * state + 1013904223) & 0xFFFFFFFF
            line = (
                "record %08d value %08x tag %03d payload %08x-%08x\n"
                % (
                    line_number,
                    state,
                    line_number % 97,
                    state ^ line_number,
                    (state * 2654435761) & 0xFFFFFFFF,
                )
            ).encode("ascii")
            if written + len(line) > size:
                line = line[: size - written]
            stream.write(line)
            written += len(line)
            line_number += 1
    return {
        "name": os.path.basename(path),
        "path": path,
        "size": written,
        "sha256": sha256_file(path),
        "seed": seed,
    }


def summarize_run(result, stdout_path, stderr_path):
    stdout = as_bytes(result.get("stdout"))
    stderr = as_bytes(result.get("stderr"))
    write_bytes(stdout_path, stdout)
    write_bytes(stderr_path, stderr)
    return {
        "returncode": result.get("returncode", 127),
        "timed_out": bool(result.get("timed_out")),
        "seconds": round(result.get("seconds", 0.0), 4),
        "stdout_path": stdout_path,
        "stderr_path": stderr_path,
        "stdout_sha256": sha256_bytes(stdout),
        "stdout_bytes": len(stdout),
        "stdout_lines": len(stdout.splitlines()),
        "stderr_tail": decode_tail(stderr, 2000),
    }


def timing_stats(values):
    if not values:
        return None
    return {
        "count": len(values),
        "min": round(min(values), 6),
        "median": round(statistics.median(values), 6),
        "mean": round(statistics.mean(values), 6),
        "max": round(max(values), 6),
    }


def index_metrics(index):
    if not isinstance(index, dict):
        return None
    modules = index.get("modules") or []
    plans = index.get("plans") or []
    call_graph = index.get("call_graph") or {}
    direct = call_graph.get("direct") or []
    indirect = call_graph.get("indirect") or []
    symbols = index.get("symbols") or {}
    resolutions = Counter()
    cross_module_targets = 0
    for edge in indirect:
        resolutions[edge.get("resolution", "unresolved")] += 1
        caller = edge.get("caller_module")
        for target in edge.get("targets") or []:
            if target.get("module") and target.get("module") != caller:
                cross_module_targets += 1
    import_candidates = []
    import_functions = set()
    internalize_symbols = set()
    import_budget_used = 0
    import_cold_rejected = 0
    import_rejection_reasons = Counter()
    inline_candidates = 0
    for plan in plans:
        for candidate in plan.get("import_candidates") or []:
            import_candidates.append(
                {
                    "module": plan.get("module"),
                    "caller": candidate.get("caller"),
                    "callee": candidate.get("callee"),
                    "callee_module": candidate.get("callee_module"),
                    "ops": candidate.get("ops"),
                    "calls": candidate.get("calls"),
                    "scc_rank": candidate.get("scc_rank"),
                }
            )
            if candidate.get("callee"):
                import_functions.add(candidate["callee"])
        import_budget_used += int(plan.get("import_budget_used") or 0)
        import_cold_rejected += int(plan.get("import_cold_rejected") or 0)
        for rejection in plan.get("import_rejections") or []:
            import_rejection_reasons[
                rejection.get("reason", "unknown")
            ] += 1
        inline_candidates += len(plan.get("inline_candidates") or [])
        for candidate in plan.get("internalize") or []:
            if candidate.get("name"):
                internalize_symbols.add(candidate["name"])
    return {
        "modules": len(modules),
        "module_ids": [module.get("id") for module in modules],
        "functions": sum(int(module.get("functions") or 0) for module in modules),
        "globals": sum(int(module.get("globals") or 0) for module in modules),
        "direct_edges": len(direct),
        "cross_module_direct_edges": sum(
            1 for edge in direct if edge.get("kind") == "cross_module_defined"
        ),
        "external_unresolved_edges": sum(
            1 for edge in direct if edge.get("kind") == "external_unresolved"
        ),
        "indirect_edges": len(indirect),
        "resolved_indirect_edges": sum(
            1 for edge in indirect if edge.get("resolved")
        ),
        "exact_indirect_edges": sum(
            1 for edge in indirect if edge.get("targets_exact")
        ),
        "unresolved_indirect_edges": sum(
            1 for edge in indirect if not edge.get("resolved")
        ),
        "indirect_target_edges": sum(
            len(edge.get("targets") or []) for edge in indirect
        ),
        "cross_module_indirect_target_edges": cross_module_targets,
        "indirect_resolutions": dict(sorted(resolutions.items())),
        "inline_candidates": inline_candidates,
        "import_candidates": len(import_candidates),
        "import_candidate_functions": sorted(import_functions),
        "import_budget_used": import_budget_used,
        "import_cold_rejected": import_cold_rejected,
        "import_rejections": sum(import_rejection_reasons.values()),
        "import_rejection_reasons": dict(
            sorted(import_rejection_reasons.items())
        ),
        "internalize_candidates": len(internalize_symbols),
        "internalize_symbols": sorted(internalize_symbols),
        "external_functions": len(symbols.get("external_functions") or []),
        "local_functions": len(symbols.get("local_functions") or []),
        "external_globals": len(symbols.get("external_globals") or []),
        "local_globals": len(symbols.get("local_globals") or []),
        "abi_compatible": index.get("abi_compatible"),
        "profile_guided": index.get("profile_guided"),
        "inline_threshold": index.get("inline_threshold"),
        "import_budget": index.get("import_budget"),
    }


def summaries_metrics(paths):
    if not paths:
        return None
    result = {
        "modules": 0,
        "missing_modules": [],
        "functions_total": 0,
        "function_definitions": 0,
        "function_declarations": 0,
        "address_taken_functions": 0,
        "function_ops": 0,
        "function_loops": 0,
        "function_ifs": 0,
        "function_allocas": 0,
        "function_loads": 0,
        "function_stores": 0,
        "direct_calls": 0,
        "indirect_calls": 0,
        "unresolved_indirect_calls": 0,
        "external_calls": 0,
        "globals_total": 0,
        "global_definitions": 0,
        "global_declarations": 0,
        "written_globals": 0,
        "escaped_globals": 0,
        "types_total": 0,
        "function_linkage": Counter(),
        "global_linkage": Counter(),
    }
    for label, path in sorted(paths.items()):
        summary = read_json(path)
        if not isinstance(summary, dict):
            result["missing_modules"].append(label)
            continue
        result["modules"] += 1
        result["types_total"] += len(summary.get("types") or [])
        for function in summary.get("functions") or []:
            result["functions_total"] += 1
            if function.get("is_declaration"):
                result["function_declarations"] += 1
            else:
                result["function_definitions"] += 1
            if function.get("address_taken"):
                result["address_taken_functions"] += 1
            field_map = {
                "ops": "function_ops",
                "loops": "function_loops",
                "ifs": "function_ifs",
                "allocas": "function_allocas",
                "loads": "function_loads",
                "stores": "function_stores",
                "direct_calls": "direct_calls",
                "indirect_calls": "indirect_calls",
                "unresolved_indirect_calls": "unresolved_indirect_calls",
                "external_calls": "external_calls",
            }
            for field, destination in field_map.items():
                result[destination] += int(function.get(field) or 0)
            result["function_linkage"][
                function.get("linkage", "unknown")
            ] += 1
        for global_value in summary.get("globals") or []:
            result["globals_total"] += 1
            if global_value.get("is_declaration"):
                result["global_declarations"] += 1
            else:
                result["global_definitions"] += 1
            if global_value.get("written"):
                result["written_globals"] += 1
            if global_value.get("escaped"):
                result["escaped_globals"] += 1
            result["global_linkage"][
                global_value.get("linkage", "unknown")
            ] += 1
    result["function_linkage"] = dict(sorted(result["function_linkage"].items()))
    result["global_linkage"] = dict(sorted(result["global_linkage"].items()))
    return result


def apply_metrics(stats_by_module):
    result = {
        "modules": 0,
        "missing_modules": [],
        "direct": 0,
        "guarded": 0,
        "switch": 0,
        "promoted": 0,
        "skipped": 0,
        "transformed_call_sites": 0,
        "target_edges": 0,
        "skipped_reasons": Counter(),
        "transformed": [],
    }
    for label, stats in sorted(stats_by_module.items()):
        if not isinstance(stats, dict):
            result["missing_modules"].append(label)
            continue
        result["modules"] += 1
        counts = stats.get("counts") or {}
        result["direct"] += int(counts.get("direct") or 0)
        result["guarded"] += int(counts.get("guarded") or 0)
        result["switch"] += int(counts.get("switch") or 0)
        result["promoted"] += int(counts.get("promoted") or 0)
        result["skipped"] += int(counts.get("skipped") or 0)
        for entry in stats.get("transformed") or []:
            result["transformed_call_sites"] += 1
            result["target_edges"] += len(entry.get("targets") or [])
            result["transformed"].append(
                {
                    "module": label,
                    "caller": entry.get("caller"),
                    "call_id": entry.get("call_id"),
                    "kind": entry.get("kind"),
                    "targets": entry.get("targets") or [],
                }
            )
        for entry in stats.get("skipped") or []:
            result["skipped_reasons"][
                entry.get("reason", "unknown")
            ] += 1
    result["skipped_reasons"] = dict(
        sorted(result["skipped_reasons"].items())
    )
    return result


def import_metrics(stats_by_module):
    result = {
        "modules": 0,
        "missing_modules": [],
        "functions": 0,
        "globals": 0,
        "declarations": 0,
        "redirected_calls": 0,
        "imported_functions": [],
        "imported_globals": [],
        "skipped": [],
    }
    for label, stats in sorted(stats_by_module.items()):
        if not isinstance(stats, dict):
            result["missing_modules"].append(label)
            continue
        result["modules"] += 1
        counts = stats.get("counts") or {}
        result["functions"] += int(counts.get("functions") or 0)
        result["globals"] += int(counts.get("globals") or 0)
        result["declarations"] += int(counts.get("declarations") or 0)
        result["redirected_calls"] += int(counts.get("redirected_calls") or 0)
        for entry in stats.get("imported_functions") or []:
            result["imported_functions"].append(
                {
                    "module": label,
                    "name": entry.get("name"),
                    "source_module": entry.get("module"),
                    "clone": entry.get("clone"),
                    "root": entry.get("root"),
                }
            )
        for entry in stats.get("imported_globals") or []:
            result["imported_globals"].append(
                {
                    "module": label,
                    "name": entry.get("name"),
                    "source_module": entry.get("module"),
                    "clone": entry.get("clone"),
                }
            )
        result["skipped"].extend(stats.get("skipped") or [])
    return result


def internalize_metrics(stats_by_module):
    result = {
        "modules": 0,
        "missing_modules": [],
        "functions": 0,
        "globals": 0,
        "skipped": 0,
        "internalized": [],
    }
    for label, stats in sorted(stats_by_module.items()):
        if not isinstance(stats, dict):
            result["missing_modules"].append(label)
            continue
        result["modules"] += 1
        counts = stats.get("counts") or {}
        result["functions"] += int(counts.get("functions") or 0)
        result["globals"] += int(counts.get("globals") or 0)
        result["skipped"] += int(counts.get("skipped") or 0)
        for entry in stats.get("internalized") or []:
            result["internalized"].append(
                {
                    "module": label,
                    "name": entry.get("name"),
                    "kind": entry.get("kind"),
                }
            )
    return result


def cir_files_metrics(paths):
    result = {
        "files": 0,
        "missing_files": [],
        "bytes": 0,
        "lines": 0,
        "ops": 0,
        "direct_call_ops": 0,
        "indirect_call_ops": 0,
        "import_markers": 0,
        "per_module": {},
    }
    for label, path in sorted(paths.items()):
        if not file_exists(path):
            result["missing_files"].append(label)
            continue
        with open(path, "rb") as stream:
            data = stream.read()
        text = decode(data)
        module = {
            "bytes": len(data),
            "lines": len(text.splitlines()),
            "ops": len(CIR_OP_RE.findall(text)),
            "direct_call_ops": len(re.findall(r"\bcir\.call\s+@", text)),
            "indirect_call_ops": len(re.findall(r"\bcir\.call\s+%", text)),
            "import_markers": text.count("__cir_import_"),
        }
        result["files"] += 1
        for field in (
            "bytes",
            "lines",
            "ops",
            "direct_call_ops",
            "indirect_call_ops",
            "import_markers",
        ):
            result[field] += module[field]
        result["per_module"][label] = module
    return result


def object_size_metrics(paths, llvm_size):
    files = [path for path in paths if file_exists(path)]
    result = {
        "files": len(files),
        "missing_files": len(paths) - len(files),
        "file_bytes": sum(os.path.getsize(path) for path in files),
        "text_bytes": None,
        "data_bytes": None,
        "bss_bytes": None,
        "dec_bytes": None,
    }
    if not files:
        return result
    if not llvm_size:
        return result
    sizes = run_command([llvm_size] + files)
    if sizes["returncode"] != 0:
        result["size_error"] = decode_tail(sizes["stderr"], 1000)
        return result
    text = data = bss = dec = 0
    parsed = 0
    for line in decode(sizes["stdout"]).splitlines()[1:]:
        fields = line.split()
        if len(fields) < 6:
            continue
        try:
            values = [int(fields[index]) for index in range(4)]
        except ValueError:
            continue
        text += values[0]
        data += values[1]
        bss += values[2]
        dec += values[3]
        parsed += 1
    if parsed:
        result["text_bytes"] = text
        result["data_bytes"] = data
        result["bss_bytes"] = bss
        result["dec_bytes"] = dec
    return result


def stage_seconds(container):
    total = 0.0
    if isinstance(container, dict):
        if "returncode" in container and "seconds" in container:
            return float(container.get("seconds") or 0.0)
        for value in container.values():
            total += stage_seconds(value)
    elif isinstance(container, list):
        for value in container:
            total += stage_seconds(value)
    return total


def fmt_seconds(value):
    if value is None:
        return "n/a"
    return "%.3fs" % value


def fmt_ms(value):
    if value is None:
        return "n/a"
    return "%.2fms" % (value * 1000.0)


def fmt_bytes(value):
    if value is None:
        return "n/a"
    if value >= 1024 * 1024:
        return "%.2fMiB" % (value / (1024.0 * 1024.0))
    if value >= 1024:
        return "%.1fKiB" % (value / 1024.0)
    return "%dB" % value


def fmt_ratio(value):
    if value is None:
        return "n/a"
    return "%.2fx" % value


def ensure_directory(path):
    os.makedirs(path, exist_ok=True)


def build_baseline(program, root, ctx, paths, stages, errors):
    labels = ctx["labels"]
    source_by_label = ctx["source_by_label"]
    os.makedirs(os.path.dirname(paths["baseline_binary"]), exist_ok=True)
    for label in labels:
        source = source_by_label[label]
        object_path = paths["baseline_objects"][label]
        include_flags = ["-I", root]
        for directory in program.get("include_dirs", []):
            include_flags.extend(["-I", os.path.join(root, directory)])
        command = (
            [ctx["clang"], "-O2", "-fno-color-diagnostics"]
            + include_flags
            + program.get("cflags", [])
            + ["-c", source, "-o", object_path]
        )
        result = run_command(command, timeout=ctx["tool_timeout"], env=ctx["env"])
        stages["baseline_compile"][label] = stage_from(result)
        if result["returncode"] != 0 or not file_exists(object_path):
            add_failure(errors, "baseline_compile", label, result)
            continue
    objects = [paths["baseline_objects"][label] for label in labels]
    if not all_present(paths["baseline_objects"], labels):
        errors.append(
            {
                "stage": "baseline_link",
                "module": "<program>",
                "error": "missing baseline object files",
            }
        )
        return
    command = (
        [ctx["clang"], "-fno-color-diagnostics"]
        + objects
        + program.get("link_flags", [])
        + ["-o", paths["baseline_binary"]]
    )
    result = run_command(command, timeout=ctx["tool_timeout"], env=ctx["env"])
    stages["baseline_link"]["baseline"] = stage_from(result)
    if result["returncode"] != 0 or not file_exists(paths["baseline_binary"]):
        add_failure(errors, "baseline_link", "<program>", result)


def compile_cir(program, root, ctx, paths, stages, errors):
    labels = ctx["labels"]
    source_by_label = ctx["source_by_label"]
    include_flags = []
    for directory in ctx["system_includes"]:
        include_flags.extend(["-isystem", directory])
    for label in labels:
        source = source_by_label[label]
        output = paths["cir_initial"][label]
        command = (
            [
                ctx["clang"],
                "-cc1",
                "-O2",
                "-triple",
                ctx["triple"],
                "-fclangir",
                "-emit-cir",
                "-resource-dir",
                ctx["resource_dir"],
                "-fno-color-diagnostics",
            ]
            + include_flags
            + ["-I", root]
            + [
                item
                for directory in program.get("include_dirs", [])
                for item in ("-I", os.path.join(root, directory))
            ]
            + program.get("cflags", [])
            + ctx["target_flags"]
            + [source, "-o", output]
        )
        result = run_command(command, timeout=ctx["tool_timeout"], env=ctx["env"])
        stages["cir_compile"][label] = stage_from(result)
        if result["returncode"] != 0 or not file_exists(output):
            add_failure(errors, "cir_compile", label, result)
            continue
        summary_result = run_command(
            [
                ctx["cir_opt"],
                output,
                "--cir-emit-summary=output=%s"
                % paths["summaries_initial"][label],
                "-o",
                os.devnull,
            ],
            timeout=ctx["tool_timeout"],
            env=ctx["env"],
        )
        stages["summary_initial"][label] = stage_from(summary_result)
        if summary_result["returncode"] != 0 or not file_exists(
            paths["summaries_initial"][label]
        ):
            add_failure(errors, "summary_initial", label, summary_result)


def run_index(summary_paths, output_path, ctx, stages, stage_name, errors):
    command = [
        ctx["cir_lto_index"],
        "--inline-threshold=%d" % ctx["inline_threshold"],
        "--import-budget=%d" % ctx["import_budget"],
        "--import-mode=%s" % ctx["import_mode"],
        "--import-max-closure-ops=%d" % ctx["import_max_closure_ops"],
        "--import-min-calls=%d" % ctx["import_min_calls"],
    ]
    if ctx.get("promote_virtual"):
        command.append("--promote-virtual")
        command.append(
            "--max-promotion-targets=%d" % ctx["max_promotion_targets"]
        )
    if ctx.get("hot_inline_threshold"):
        command.append(
            "--hot-inline-threshold=%d" % ctx["hot_inline_threshold"]
        )
        command.append(
            "--hot-closure-budget=%d" % ctx.get("hot_closure_budget", 1000)
        )
    if ctx.get("profile_path"):
        command.append("--profile=%s" % ctx["profile_path"])
    command += summary_paths + ["-o", output_path]
    result = run_command(command, timeout=ctx["tool_timeout"], env=ctx["env"])
    stages[stage_name]["index"] = stage_from(result)
    if result["returncode"] != 0 or not file_exists(output_path):
        add_failure(errors, stage_name, "<index>", result)
        return None
    index = read_json(output_path)
    if not isinstance(index, dict):
        errors.append(
            {
                "stage": stage_name,
                "module": "<index>",
                "error": "index output is not valid JSON",
            }
        )
        return None
    return index


def plan_for(index, label):
    if not isinstance(index, dict):
        return None
    for plan in index.get("plans") or []:
        if plan.get("module") == label:
            return plan
    return None


def apply_index_plan(
    index_path,
    index,
    label,
    source_cir,
    output_cir,
    stats_path,
    ctx,
    stages,
    stage_name,
    errors,
    critical=True,
):
    if not index_path:
        return source_cir
    options = "index=%s module=%s stats=%s" % (index_path, label, stats_path)
    if ctx.get("devirt_max_guarded_targets"):
        options += " max-guarded-targets=%d" % ctx[
            "devirt_max_guarded_targets"
        ]
    command = [
        ctx["cir_opt"],
        source_cir,
        "--cir-apply-index=%s" % options,
        "-o",
        output_cir,
    ]
    result = run_command(command, timeout=ctx["tool_timeout"], env=ctx["env"])
    stages[stage_name][label] = stage_from(result)
    if result["returncode"] != 0 or not file_exists(output_cir):
        add_failure(
            errors if critical else stages.setdefault("warnings", []),
            stage_name,
            label,
            result,
        )
        return source_cir
    verify = run_command(
        [ctx["cir_opt"], output_cir, "-o", os.devnull],
        timeout=ctx["tool_timeout"],
        env=ctx["env"],
    )
    stages[stage_name + "_verify"][label] = stage_from(verify)
    if verify["returncode"] != 0:
        add_failure(errors, stage_name + "_verify", label, verify)
    return output_cir


def run_program(program, ctx):
    program = dict(program)
    if ctx.get("hidden_visibility"):
        program["cflags"] = list(program.get("cflags", [])) + [
            "-fvisibility=hidden"
        ]
    name = program["name"]
    root = os.path.abspath(os.path.join(ctx["bench_dir"], program["root"]))
    labels = []
    source_by_label = {}
    for index, source in enumerate(program["sources"]):
        stem = os.path.splitext(os.path.basename(source))[0]
        label = "tu_%02d_%s" % (index, stem)
        labels.append(label)
        source_by_label[label] = os.path.join(root, source)
    local_ctx = dict(ctx)
    local_ctx["labels"] = labels
    local_ctx["source_by_label"] = source_by_label
    profile_path = None
    if program.get("profile"):
        base = ctx.get("manifest_dir", SCRIPT_DIR)
        profile_path = os.path.abspath(os.path.join(base, program["profile"]))
    elif ctx.get("profile_dir"):
        candidate = os.path.join(ctx["profile_dir"], name + ".json")
        if os.path.isfile(candidate):
            profile_path = os.path.abspath(candidate)
    local_ctx["profile_path"] = profile_path

    prog_dir = os.path.join(ctx["out_dir"], name)
    if os.path.exists(prog_dir):
        shutil.rmtree(prog_dir)
    ensure_directory(prog_dir)
    directories = {
        "cir_initial": "cir/initial",
        "summaries_initial": "summaries/initial",
        "index_initial": "index",
        "apply_initial": "apply/initial",
        "summaries_after_apply": "summaries/after_apply",
        "index_after_apply": "index",
        "import": "import",
        "inline": "inline",
        "summaries_after_inline": "summaries/after_inline",
        "apply_post": "apply/post",
        "internalize": "internalize",
        "final": "final",
        "summaries_final": "summaries/final",
        "optimized_objects": "objects/optimized",
        "baseline_objects": "objects/baseline",
        "bin": "bin",
        "run": "run",
        "logs": "logs",
    }
    directories = {
        key: os.path.join(prog_dir, value) for key, value in directories.items()
    }
    for directory in directories.values():
        ensure_directory(directory)

    paths = {
        "cir_initial": {
            label: os.path.join(directories["cir_initial"], label + ".cir")
            for label in labels
        },
        "summaries_initial": {
            label: os.path.join(
                directories["summaries_initial"], label + ".summary.json"
            )
            for label in labels
        },
        "index_initial": os.path.join(directories["index_initial"], "initial.json"),
        "applied": {
            label: os.path.join(directories["apply_initial"], label + ".cir")
            for label in labels
        },
        "apply_stats": {
            label: os.path.join(directories["apply_initial"], label + ".json")
            for label in labels
        },
        "summaries_after_apply": {
            label: os.path.join(
                directories["summaries_after_apply"], label + ".summary.json"
            )
            for label in labels
        },
        "index_after_apply": os.path.join(
            directories["index_after_apply"], "after_apply.json"
        ),
        "imported": {
            label: os.path.join(directories["import"], label + ".cir")
            for label in labels
        },
        "import_stats": {
            label: os.path.join(directories["import"], label + ".json")
            for label in labels
        },
        "inlined": {
            label: os.path.join(directories["inline"], label + ".cir")
            for label in labels
        },
        "summaries_after_inline": {
            label: os.path.join(
                directories["summaries_after_inline"], label + ".summary.json"
            )
            for label in labels
        },
        "index_post": os.path.join(directories["index_after_apply"], "post.json"),
        "postapplied": {
            label: os.path.join(directories["apply_post"], label + ".cir")
            for label in labels
        },
        "apply_post_stats": {
            label: os.path.join(directories["apply_post"], label + ".json")
            for label in labels
        },
        "internalized": {
            label: os.path.join(directories["internalize"], label + ".cir")
            for label in labels
        },
        "internalize_stats": {
            label: os.path.join(directories["internalize"], label + ".json")
            for label in labels
        },
        "final": {
            label: os.path.join(directories["final"], label + ".cir")
            for label in labels
        },
        "summaries_final": {
            label: os.path.join(
                directories["summaries_final"], label + ".summary.json"
            )
            for label in labels
        },
        "optimized_objects": {
            label: os.path.join(
                directories["optimized_objects"], label + ".o"
            )
            for label in labels
        },
        "baseline_objects": {
            label: os.path.join(directories["baseline_objects"], label + ".o")
            for label in labels
        },
        "baseline_binary": os.path.join(directories["bin"], "baseline"),
        "optimized_binary": os.path.join(directories["bin"], "optimized"),
        "run": directories["run"],
        "logs": directories["logs"],
    }

    stages = {
        "baseline_compile": {},
        "baseline_link": {},
        "cir_compile": {},
        "summary_initial": {},
        "index_initial": {},
        "apply_initial": {},
        "apply_initial_verify": {},
        "summary_after_apply": {},
        "index_after_apply": {},
        "import": {},
        "inline": {},
        "inline_verify": {},
        "summary_after_inline": {},
        "index_post": {},
        "apply_post": {},
        "apply_post_verify": {},
        "internalize": {},
        "cleanup": {},
        "cleanup_verify": {},
        "summary_final": {},
        "emit_obj": {},
        "optimized_link": {},
        "baseline_run": {},
        "optimized_run": {},
        "warnings": [],
    }
    errors = []
    warnings = stages["warnings"]

    log("%s: baseline build (%d TUs)" % (name, len(labels)))
    build_baseline(program, root, local_ctx, paths, stages, errors)

    log("%s: CIR compile + summaries" % name)
    compile_cir(program, root, local_ctx, paths, stages, errors)

    current = dict(paths["cir_initial"])
    index_initial = None
    index_after_apply = None
    index_post = None
    apply_stats_initial = {}
    import_stats = {}
    apply_stats_post = {}
    internalize_stats = {}

    cir_ready = all_present(paths["cir_initial"], labels)
    summaries_ready = all_present(paths["summaries_initial"], labels)
    if cir_ready and summaries_ready:
        log("%s: initial index" % name)
        index_initial = run_index(
            [paths["summaries_initial"][label] for label in labels],
            paths["index_initial"],
            local_ctx,
            stages,
            "index_initial",
            errors,
        )
        index_path_initial = (
            paths["index_initial"] if index_initial is not None else None
        )

        log("%s: apply initial index" % name)
        for label in labels:
            source_cir = paths["cir_initial"][label]
            output_cir = paths["applied"][label]
            current[label] = apply_index_plan(
                index_path_initial,
                index_initial,
                label,
                source_cir,
                output_cir,
                paths["apply_stats"][label],
                local_ctx,
                stages,
                "apply_initial",
                errors,
            )
            apply_stats_initial[label] = read_json(paths["apply_stats"][label])
            if file_exists(current[label]):
                summary_result = run_command(
                    [
                        ctx["cir_opt"],
                        current[label],
                        "--cir-emit-summary=output=%s"
                        % paths["summaries_after_apply"][label],
                        "-o",
                        os.devnull,
                    ],
                    timeout=ctx["tool_timeout"],
                    env=ctx["env"],
                )
                stages["summary_after_apply"][label] = stage_from(summary_result)
                if summary_result["returncode"] != 0 or not file_exists(
                    paths["summaries_after_apply"][label]
                ):
                    add_failure(
                        errors, "summary_after_apply", label, summary_result
                    )

        if all_present(paths["summaries_after_apply"], labels):
            log("%s: re-index after devirtualization" % name)
            index_after_apply = run_index(
                [paths["summaries_after_apply"][label] for label in labels],
                paths["index_after_apply"],
                local_ctx,
                stages,
                "index_after_apply",
                errors,
            )
        else:
            errors.append(
                {
                    "stage": "index_after_apply",
                    "module": "<index>",
                    "error": "missing summaries after apply",
                }
            )
        index_path_after_apply = (
            paths["index_after_apply"]
            if index_after_apply is not None
            else None
        )

        log("%s: import + inline" % name)
        for label in labels:
            applied = current[label]
            imported = paths["imported"][label]
            inlined = paths["inlined"][label]
            plan = plan_for(index_after_apply, label)
            candidates = (plan or {}).get("import_candidates") or []
            current[label] = applied
            if ctx["skip_import"]:
                continue
            if not candidates or not index_path_after_apply:
                continue
            import_result = run_command(
                [
                    ctx["cir_opt"],
                    applied,
                    "--cir-import-index=index=%s module=%s cir-dir=%s stats=%s"
                    % (
                        index_path_after_apply,
                        label,
                        directories["cir_initial"],
                        paths["import_stats"][label],
                    ),
                    "-o",
                    imported,
                ],
                timeout=ctx["tool_timeout"],
                env=ctx["env"],
            )
            stages["import"][label] = stage_from(import_result)
            import_stats[label] = read_json(paths["import_stats"][label])
            if import_result["returncode"] != 0 or not file_exists(imported):
                add_failure(warnings, "import", label, import_result)
                continue
            current[label] = imported
            inline_result = run_command(
                [
                    ctx["cir_opt"],
                    imported,
                    # The generic MLIR inliner only rewrites terminators of
                    # top-level blocks. Real C functions often return early
                    # from nested cir.scope/cir.if regions, so flatten the
                    # CFG before inlining.
                    "--cir-flatten-cfg",
                    "--cir-goto-solver",
                    "--inline=inlining-threshold=%d"
                    % program.get(
                        "inlining_threshold", ctx["inlining_threshold"]
                    ),
                    "--symbol-dce",
                    "-o",
                    inlined,
                ],
                timeout=ctx["tool_timeout"],
                env=ctx["env"],
            )
            stages["inline"][label] = stage_from(inline_result)
            if inline_result["returncode"] != 0 or not file_exists(inlined):
                add_failure(warnings, "inline", label, inline_result)
                continue
            verify = run_command(
                [ctx["cir_opt"], inlined, "-o", os.devnull],
                timeout=ctx["tool_timeout"],
                env=ctx["env"],
            )
            stages["inline_verify"][label] = stage_from(verify)
            if verify["returncode"] != 0:
                add_failure(warnings, "inline_verify", label, verify)
                continue
            current[label] = inlined

        for label in labels:
            if not file_exists(current[label]):
                continue
            summary_result = run_command(
                [
                    ctx["cir_opt"],
                    current[label],
                    "--cir-emit-summary=output=%s"
                    % paths["summaries_after_inline"][label],
                    "-o",
                    os.devnull,
                ],
                timeout=ctx["tool_timeout"],
                env=ctx["env"],
            )
            stages["summary_after_inline"][label] = stage_from(summary_result)
            if summary_result["returncode"] != 0 or not file_exists(
                paths["summaries_after_inline"][label]
            ):
                add_failure(errors, "summary_after_inline", label, summary_result)

        if all_present(paths["summaries_after_inline"], labels):
            log("%s: post-inline index" % name)
            index_post = run_index(
                [paths["summaries_after_inline"][label] for label in labels],
                paths["index_post"],
                local_ctx,
                stages,
                "index_post",
                errors,
            )
        else:
            errors.append(
                {
                    "stage": "index_post",
                    "module": "<index>",
                    "error": "missing summaries after inline",
                }
            )
        index_path_post = (
            paths["index_post"] if index_post is not None else None
        )

        log("%s: apply post index" % name)
        for label in labels:
            postapplied = paths["postapplied"][label]
            current[label] = apply_index_plan(
                index_path_post,
                index_post,
                label,
                current[label],
                postapplied,
                paths["apply_post_stats"][label],
                local_ctx,
                stages,
                "apply_post",
                errors,
            )
            apply_stats_post[label] = read_json(
                paths["apply_post_stats"][label]
            )

        log("%s: internalize + cleanup" % name)
        for label in labels:
            internally = current[label]
            internalized = paths["internalized"][label]
            if index_path_post:
                internalize_result = run_command(
                    [
                        ctx["cir_opt"],
                        internally,
                        "--cir-internalize-index=index=%s module=%s stats=%s"
                        % (index_path_post, label, paths["internalize_stats"][label]),
                        "-o",
                        internalized,
                    ],
                    timeout=ctx["tool_timeout"],
                    env=ctx["env"],
                )
                stages["internalize"][label] = stage_from(internalize_result)
                internalize_stats[label] = read_json(
                    paths["internalize_stats"][label]
                )
                if (
                    internalize_result["returncode"] == 0
                    and file_exists(internalized)
                ):
                    internally = internalized
                else:
                    add_failure(
                        warnings, "internalize", label, internalize_result
                    )
            cleaned = paths["final"][label]
            cleanup_result = run_command(
                [
                    ctx["cir_opt"],
                    internally,
                    "--cir-simplify",
                    "--cir-canonicalize",
                    "--cir-hoist-allocas",
                    "-o",
                    cleaned,
                ],
                timeout=ctx["tool_timeout"],
                env=ctx["env"],
            )
            stages["cleanup"][label] = stage_from(cleanup_result)
            if cleanup_result["returncode"] != 0 or not file_exists(cleaned):
                add_failure(warnings, "cleanup", label, cleanup_result)
                cleaned = internally
            else:
                verify = run_command(
                    [ctx["cir_opt"], cleaned, "-o", os.devnull],
                    timeout=ctx["tool_timeout"],
                    env=ctx["env"],
                )
                stages["cleanup_verify"][label] = stage_from(verify)
                if verify["returncode"] != 0:
                    add_failure(warnings, "cleanup_verify", label, verify)
                    cleaned = internally
            current[label] = cleaned
            if file_exists(cleaned):
                summary_result = run_command(
                    [
                        ctx["cir_opt"],
                        cleaned,
                        "--cir-emit-summary=output=%s"
                        % paths["summaries_final"][label],
                        "-o",
                        os.devnull,
                    ],
                    timeout=ctx["tool_timeout"],
                    env=ctx["env"],
                )
                stages["summary_final"][label] = stage_from(summary_result)
                if summary_result["returncode"] != 0 or not file_exists(
                    paths["summaries_final"][label]
                ):
                    add_failure(
                        warnings, "summary_final", label, summary_result
                    )
    else:
        errors.append(
            {
                "stage": "pipeline",
                "module": "<program>",
                "error": "CIR or initial summaries missing; pipeline skipped",
            }
        )

    log("%s: lower final CIR to objects" % name)
    for label in labels:
        final_cir = current.get(label)
        object_path = paths["optimized_objects"][label]
        if not file_exists(final_cir):
            errors.append(
                {
                    "stage": "emit_obj",
                    "module": label,
                    "error": "missing final CIR: %s" % final_cir,
                }
            )
            continue
        emit = run_command(
            [
                ctx["clang"],
                "-cc1",
                "-O2",
                "-triple",
                ctx["triple"],
                "-fclangir",
                "-emit-obj",
                "-fno-color-diagnostics",
            ]
            + ctx["target_flags"]
            + [
                final_cir,
                "-o",
                object_path,
            ],
            timeout=ctx["tool_timeout"],
            env=ctx["env"],
        )
        stages["emit_obj"][label] = stage_from(emit)
        if emit["returncode"] != 0 or not file_exists(object_path):
            add_failure(errors, "emit_obj", label, emit)

    if all_present(paths["optimized_objects"], labels):
        log("%s: link optimized binary" % name)
        link = run_command(
            [ctx["clang"], "-fno-color-diagnostics"]
            + [paths["optimized_objects"][label] for label in labels]
            + program.get("link_flags", [])
            + ["-o", paths["optimized_binary"]],
            timeout=ctx["tool_timeout"],
            env=ctx["env"],
        )
        stages["optimized_link"]["optimized"] = stage_from(link)
        if link["returncode"] != 0 or not file_exists(paths["optimized_binary"]):
            add_failure(errors, "optimized_link", "<program>", link)
    else:
        errors.append(
            {
                "stage": "optimized_link",
                "module": "<program>",
                "error": "missing optimized object files",
            }
        )

    # Warm run captures the output used for correctness comparison. Measured
    # runs discard output to avoid pipe-capture overhead dominating short
    # benchmarks.
    input_info = None
    stdin_path = None
    generated_input = program.get("generate_input")
    if generated_input:
        input_name = os.path.basename(
            str(generated_input.get("name", "input.bin"))
        )
        input_path = os.path.join(paths["run"], input_name)
        try:
            input_info = write_generated_input(input_path, generated_input)
            input_info["name"] = input_name
            input_info["path"] = input_path
        except (OSError, ValueError) as exc:
            errors.append(
                {
                    "stage": "generate_input",
                    "module": "<program>",
                    "error": "%s: %s" % (type(exc).__name__, exc),
                }
            )
    if program.get("stdin"):
        stdin_name = os.path.basename(str(program["stdin"]))
        stdin_path = os.path.join(paths["run"], stdin_name)
        if not file_exists(stdin_path):
            errors.append(
                {
                    "stage": "prepare_stdin",
                    "module": "<program>",
                    "error": "missing stdin file: %s" % stdin_path,
                }
            )
    run_args = [
        str(arg)
        .replace("{run_dir}", paths["run"])
        .replace("{input}", (input_info or {}).get("name", ""))
        for arg in (program.get("run_args") or [])
    ]
    timeout = ctx["run_timeout_override"] or program.get("timeout", 120)
    repeats = ctx["repeats_override"] or program.get("run_repeats", 3)
    baseline_info = None
    optimized_info = None
    baseline_stdout = b""
    optimized_stdout = b""
    baseline_output_path = os.path.join(paths["run"], "baseline.stdout")
    baseline_error_path = os.path.join(paths["run"], "baseline.stderr")
    optimized_output_path = os.path.join(paths["run"], "optimized.stdout")
    optimized_error_path = os.path.join(paths["run"], "optimized.stderr")

    if file_exists(paths["baseline_binary"]):
        log("%s: baseline run" % name)
        warm = run_command(
            [paths["baseline_binary"]] + run_args,
            cwd=paths["run"],
            timeout=timeout,
            env=ctx["env"],
            stdin_path=stdin_path,
        )
        stages["baseline_run"]["baseline"] = stage_from(warm)
        baseline_stdout = as_bytes(warm.get("stdout"))
        baseline_info = summarize_run(
            warm, baseline_output_path, baseline_error_path
        )
    if file_exists(paths["optimized_binary"]):
        log("%s: optimized run" % name)
        warm = run_command(
            [paths["optimized_binary"]] + run_args,
            cwd=paths["run"],
            timeout=timeout,
            env=ctx["env"],
            stdin_path=stdin_path,
        )
        stages["optimized_run"]["optimized"] = stage_from(warm)
        optimized_stdout = as_bytes(warm.get("stdout"))
        optimized_info = summarize_run(
            warm, optimized_output_path, optimized_error_path
        )

    comparison = None
    if baseline_info is not None and optimized_info is not None:
        compare_config = program.get("compare") or {"mode": "exact"}
        mode = compare_config.get("mode", "exact")
        normalization = program.get("normalize") or []
        if mode == "bytes":
            comparison = compare_bytes(baseline_stdout, optimized_stdout)
            comparison["normalization"] = []
        else:
            baseline_text = decode(baseline_stdout)
            optimized_text = decode(optimized_stdout)
            normalized_baseline = normalize_text(
                baseline_text, normalization
            )
            normalized_optimized = normalize_text(
                optimized_text, normalization
            )
            comparison = compare_texts(
                normalized_baseline,
                normalized_optimized,
                compare_config,
            )
            comparison["raw_equal"] = baseline_stdout == optimized_stdout
            comparison["normalization"] = normalization
        comparison["exit_equal"] = (
            baseline_info["returncode"] == optimized_info["returncode"]
        )
        expected_exit = int(program.get("expected_exit_code", 0))
        comparison["expected_exit_code"] = expected_exit
        comparison["baseline_exit_ok"] = (
            baseline_info["returncode"] == expected_exit
            and not baseline_info["timed_out"]
        )
        comparison["optimized_exit_ok"] = (
            optimized_info["returncode"] == expected_exit
            and not optimized_info["timed_out"]
        )
        comparison["match"] = bool(
            comparison["match"]
            and comparison["exit_equal"]
            and comparison["baseline_exit_ok"]
            and comparison["optimized_exit_ok"]
        )
        if not comparison["match"]:
            mismatch = {
                "stage": "output_compare",
                "module": "<program>",
                "exit_equal": comparison["exit_equal"],
                "baseline_returncode": baseline_info["returncode"],
                "optimized_returncode": optimized_info["returncode"],
            }
            if "first_diff" in comparison:
                mismatch["first_diff"] = comparison["first_diff"]
            if "first_diff_offset" in comparison:
                mismatch["first_diff_offset"] = comparison[
                    "first_diff_offset"
                ]
                mismatch["baseline_window"] = comparison["baseline_window"]
                mismatch["optimized_window"] = comparison["optimized_window"]
            if "numeric" in comparison:
                mismatch["numeric"] = comparison["numeric"]
            if "segment_mismatch" in comparison.get("numeric", {}):
                mismatch["first_diff"] = comparison["numeric"][
                    "segment_mismatch"
                ]
            errors.append(mismatch)

    timing = None
    if file_exists(paths["baseline_binary"]) and file_exists(
        paths["optimized_binary"]
    ):
        log("%s: timing (%d repeats)" % (name, repeats))
        pairs = []
        for repeat in range(repeats):
            order = [
                ("baseline", paths["baseline_binary"]),
                ("optimized", paths["optimized_binary"]),
            ]
            if repeat % 2:
                order.reverse()
            pair = {}
            for kind, binary in order:
                command = [binary] + run_args
                if ctx.get("pin_cpu") is not None:
                    command = [
                        "taskset",
                        "-c",
                        str(ctx["pin_cpu"]),
                    ] + command
                result = run_command(
                    command,
                    cwd=paths["run"],
                    timeout=timeout,
                    capture=False,
                    env=ctx["env"],
                    stdin_path=stdin_path,
                )
                pair[kind] = {
                    "returncode": result["returncode"],
                    "seconds": round(result["seconds"], 6),
                    "timed_out": result["timed_out"],
                }
            pairs.append(pair)
        baseline_times = [
            pair["baseline"]["seconds"]
            for pair in pairs
            if pair["baseline"]["returncode"] == 0
            and not pair["baseline"]["timed_out"]
        ]
        optimized_times = [
            pair["optimized"]["seconds"]
            for pair in pairs
            if pair["optimized"]["returncode"] == 0
            and not pair["optimized"]["timed_out"]
        ]
        baseline_stats = timing_stats(baseline_times)
        optimized_stats = timing_stats(optimized_times)
        speedup = None
        if (
            baseline_stats
            and optimized_stats
            and optimized_stats["median"] > 0
        ):
            speedup = baseline_stats["median"] / optimized_stats["median"]
        meaningful = bool(
            baseline_stats
            and optimized_stats
            and min(
                baseline_stats["median"], optimized_stats["median"]
            )
            >= 0.01
        )
        timing = {
            "repeats": repeats,
            "pairs": pairs,
            "baseline": baseline_stats,
            "optimized": optimized_stats,
            "speedup_median": speedup,
            "runtime_meaningful": meaningful,
        }

    initial_metrics = index_metrics(index_initial)
    after_apply_metrics = index_metrics(index_after_apply)
    post_metrics = index_metrics(index_post)
    summaries_initial_metrics = summaries_metrics(paths["summaries_initial"])
    summaries_after_apply_metrics = summaries_metrics(
        paths["summaries_after_apply"]
    )
    summaries_after_inline_metrics = summaries_metrics(
        paths["summaries_after_inline"]
    )
    summaries_final_metrics = summaries_metrics(paths["summaries_final"])
    apply_initial_metrics = apply_metrics(apply_stats_initial)
    apply_post_metrics = apply_metrics(apply_stats_post)
    import_metrics_result = import_metrics(import_stats)
    internalize_metrics_result = internalize_metrics(internalize_stats)
    cir_initial_metrics = cir_files_metrics(paths["cir_initial"])
    cir_final_metrics = cir_files_metrics(
        {label: current.get(label) for label in labels}
    )
    baseline_object_metrics = object_size_metrics(
        [paths["baseline_objects"][label] for label in labels],
        ctx["llvm_size"],
    )
    optimized_object_metrics = object_size_metrics(
        [paths["optimized_objects"][label] for label in labels],
        ctx["llvm_size"],
    )
    baseline_binary_metrics = object_size_metrics(
        [paths["baseline_binary"]], ctx["llvm_size"]
    )
    optimized_binary_metrics = object_size_metrics(
        [paths["optimized_binary"]], ctx["llvm_size"]
    )
    baseline_build_seconds = stage_seconds(stages["baseline_compile"]) + (
        (stages["baseline_link"].get("baseline") or {}).get("seconds", 0.0)
        if isinstance(stages["baseline_link"].get("baseline"), dict)
        else 0.0
    )
    optimized_build_seconds = sum(
        stage_seconds(stages[key])
        for key in (
            "cir_compile",
            "summary_initial",
            "index_initial",
            "apply_initial",
            "apply_initial_verify",
            "summary_after_apply",
            "index_after_apply",
            "import",
            "inline",
            "inline_verify",
            "summary_after_inline",
            "index_post",
            "apply_post",
            "apply_post_verify",
            "internalize",
            "cleanup",
            "cleanup_verify",
            "summary_final",
            "emit_obj",
            "optimized_link",
        )
    )

    critical_failure = bool(errors)
    run_ok = bool(
        baseline_info
        and optimized_info
        and comparison
        and comparison.get("match")
    )
    if critical_failure:
        status = "fail"
    elif warnings:
        status = "pass_with_warnings"
    elif run_ok:
        status = "pass"
    else:
        status = "fail"

    metrics = {
        "tu_count": len(labels),
        "labels": labels,
        "index_initial": initial_metrics,
        "index_after_apply": after_apply_metrics,
        "index_post": post_metrics,
        "summaries_initial": summaries_initial_metrics,
        "summaries_after_apply": summaries_after_apply_metrics,
        "summaries_after_inline": summaries_after_inline_metrics,
        "summaries_final": summaries_final_metrics,
        "apply_initial": apply_initial_metrics,
        "apply_post": apply_post_metrics,
        "import": import_metrics_result,
        "internalize": internalize_metrics_result,
        "cir_initial": cir_initial_metrics,
        "cir_final": cir_final_metrics,
        "objects_baseline": baseline_object_metrics,
        "objects_optimized": optimized_object_metrics,
        "binary_baseline": baseline_binary_metrics,
        "binary_optimized": optimized_binary_metrics,
        "timings": {
            "baseline_build_seconds": round(baseline_build_seconds, 4),
            "optimized_build_seconds": round(optimized_build_seconds, 4),
            "optimized_over_baseline_build": (
                round(optimized_build_seconds / baseline_build_seconds, 4)
                if baseline_build_seconds
                else None
            ),
        },
        "runtime": timing,
    }

    result = {
        "program": name,
        "description": program.get("description", ""),
        "status": status,
        "root": root,
        "sources": program["sources"],
        "source_labels": {
            label: os.path.relpath(source_by_label[label], root)
            for label in labels
        },
        "config": {
            "cflags": program.get("cflags", []),
            "link_flags": program.get("link_flags", []),
            "run_args": run_args,
            "normalize": program.get("normalize", []),
            "compare": program.get("compare") or {"mode": "exact"},
            "inlining_threshold": program.get(
                "inlining_threshold", ctx["inlining_threshold"]
            ),
            "profile": profile_path,
            "hot_inline_threshold": ctx["hot_inline_threshold"],
            "hot_closure_budget": ctx["hot_closure_budget"],
            "import_enabled": not ctx["skip_import"],
            "import_mode": ctx["import_mode"],
            "import_max_closure_ops": ctx["import_max_closure_ops"],
            "import_min_calls": ctx["import_min_calls"],
            "devirt_max_guarded_targets": ctx[
                "devirt_max_guarded_targets"
            ],
            "promote_virtual": ctx["promote_virtual"],
            "max_promotion_targets": ctx["max_promotion_targets"],
            "pin_cpu": ctx.get("pin_cpu"),
            "skip_import": ctx["skip_import"],
            "stdin": os.path.basename(str(program["stdin"]))
            if program.get("stdin")
            else None,
            "input": input_info,
            "timeout": timeout,
            "run_repeats": repeats,
        },
        "metrics": metrics,
        "output": {
            "baseline": baseline_info,
            "optimized": optimized_info,
            "comparison": comparison,
        },
        "errors": errors,
        "warnings": warnings,
        "stages": stages,
        "workspace": prog_dir,
    }
    write_json(os.path.join(prog_dir, "result.json"), result)
    log(
        "%s: %s (initial indirect %s -> final %s, imports %s)"
        % (
            name,
            status,
            (initial_metrics or {}).get("indirect_edges", "n/a"),
            (post_metrics or {}).get("indirect_edges", "n/a"),
            (import_metrics_result or {}).get("functions", "n/a"),
        )
    )
    return result


def observations_for(result):
    observations = []
    initial = result["metrics"].get("index_initial") or {}
    after_apply = result["metrics"].get("index_after_apply") or {}
    post = result["metrics"].get("index_post") or {}
    apply_initial = result["metrics"].get("apply_initial") or {}
    import_result = result["metrics"].get("import") or {}
    runtime = result["metrics"].get("runtime") or {}
    if (
        initial.get("cross_module_indirect_target_edges", 0) > 0
        and apply_initial.get("transformed_call_sites", 0) > 0
    ):
        observations.append(
            "devirtualized %d cross-TU target edges at %d call site(s)"
            % (
                initial["cross_module_indirect_target_edges"],
                apply_initial["transformed_call_sites"],
            )
        )
    if (
        after_apply.get("cross_module_direct_edges", 0) > 0
        and import_result.get("functions", 0) == 0
    ):
        if not result["config"].get("import_enabled", True):
            observations.append(
                "after-apply index has %d cross-module direct edge(s); import "
                "is disabled (devirt-only)"
                % after_apply["cross_module_direct_edges"]
            )
        elif after_apply.get("import_rejections", 0) > 0:
            observations.append(
                "after-apply index has %d cross-module direct edge(s); all "
                "import candidates were rejected"
                % after_apply["cross_module_direct_edges"]
            )
        else:
            observations.append(
                "after-apply index has %d cross-module direct edge(s); none "
                "fits the ops/closure budget"
                % after_apply["cross_module_direct_edges"]
            )
    if import_result.get("functions", 0) > 0:
        observations.append(
            "imported %d function(s) and redirected %d call(s)"
            % (
                import_result["functions"],
                import_result.get("redirected_calls", 0),
            )
        )
    rejections = after_apply.get("import_rejections", 0)
    if rejections:
        observations.append(
            "rejected %d import candidate(s): %s"
            % (
                rejections,
                ", ".join(
                    "%s=%d" % item
                    for item in sorted(
                        (after_apply.get("import_rejection_reasons") or {}).items()
                    )
                ),
            )
        )
    if (
        initial
        and post
        and post.get("indirect_edges", 0) > initial.get("indirect_edges", 0)
        and import_result.get("functions", 0) > 0
    ):
        observations.append(
            "inlining duplicated indirect call sites: %d -> %d"
            % (
                initial.get("indirect_edges", 0),
                post.get("indirect_edges", 0),
            )
        )
    if post and initial:
        observations.append(
            "indirect edges %d -> %d (resolved %d -> %d)"
            % (
                initial.get("indirect_edges", 0),
                post.get("indirect_edges", 0),
                initial.get("resolved_indirect_edges", 0),
                post.get("resolved_indirect_edges", 0),
            )
        )
    objects_baseline = result["metrics"].get("objects_baseline") or {}
    objects_optimized = result["metrics"].get("objects_optimized") or {}
    baseline_text = objects_baseline.get("text_bytes")
    optimized_text = objects_optimized.get("text_bytes")
    if baseline_text and optimized_text:
        text_ratio = optimized_text / baseline_text
        if text_ratio >= 1.10:
            observations.append(
                "CIR object .text is %.2fx the native -O2 .text (code-size "
                "regression)" % text_ratio
            )
        elif text_ratio <= 0.90:
            observations.append(
                "CIR object .text is %.2fx the native -O2 .text" % text_ratio
            )
    speedup = runtime.get("speedup_median")
    if speedup is not None:
        if runtime.get("runtime_meaningful") and speedup >= 1.05:
            observations.append("runtime improved %.2fx" % speedup)
        elif runtime.get("runtime_meaningful") and speedup <= 0.95:
            observations.append("runtime regressed %.2fx" % speedup)
        elif not runtime.get("runtime_meaningful"):
            observations.append(
                "runtime below 10ms; timing is noisy and not treated as "
                "evidence"
            )
    return observations


def render_report(results):
    lines = []
    lines.append("# CIR scale harness results")
    lines.append("")
    lines.append("Generated: `%s`" % results["generated_at"])
    lines.append("")
    summary = results["summary"]
    lines.append(
        "Programs: **%d**, pass: **%d**, pass with warnings: **%d**, "
        "fail: **%d**"
        % (
            summary["programs"],
            summary["passed"],
            summary["passed_with_warnings"],
            summary["failed"],
        )
    )
    lines.append("")
    lines.append(
        "Command: `%s`" % " ".join(results["config"]["command"])
    )
    lines.append("")
    totals = results.get("totals") or {}
    lines.append("## Totals")
    lines.append("")
    lines.append("- TUs: %d" % totals.get("tu_count", 0))
    lines.append(
        "- Initial indirect edges: %d; cross-TU target edges: %d"
        % (
            totals.get("initial_indirect_edges", 0),
            totals.get("initial_cross_module_targets", 0),
        )
    )
    lines.append(
        "- Devirtualized: %d call site(s), %d target edge(s)"
        % (
            totals.get("devirtualized_call_sites", 0),
            totals.get("devirtualized_target_edges", 0),
        )
    )
    lines.append(
        "- Imported: %d function(s), %d global(s), %d redirected call(s)"
        % (
            totals.get("imported_functions", 0),
            totals.get("imported_globals", 0),
            totals.get("redirected_calls", 0),
        )
    )
    lines.append(
        "- Internalized functions: %d"
        % totals.get("internalized_functions", 0)
    )
    lines.append(
        "- CIR ops: %d -> %d"
        % (totals.get("cir_ops_initial", 0), totals.get("cir_ops_final", 0))
    )
    lines.append(
        "- Build time: native %s, CIR pipeline %s"
        % (
            fmt_seconds(totals.get("baseline_build_seconds")),
            fmt_seconds(totals.get("optimized_build_seconds")),
        )
    )
    lines.append("- Harness wall time: %s" % fmt_seconds(totals.get("wall_seconds")))
    lines.append("")
    lines.append("## Overview")
    lines.append("")
    lines.append(
        "| Program | TUs | Status | Output | Indirect (resolved/exact) "
        "| Cross-TU targets | Devirt | Imports | Final indirect | CIR ops "
        "| text (native/CIR) | Runtime (native/CIR) | Build (native/CIR) |"
    )
    lines.append(
        "|---|---:|---|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|"
    )
    for result in results["programs"]:
        metrics = result["metrics"]
        initial = metrics.get("index_initial") or {}
        post = metrics.get("index_post") or {}
        apply_initial = metrics.get("apply_initial") or {}
        import_result = metrics.get("import") or {}
        runtime = metrics.get("runtime") or {}
        cir_initial = metrics.get("cir_initial") or {}
        cir_final = metrics.get("cir_final") or {}
        objects_baseline = metrics.get("objects_baseline") or {}
        objects_optimized = metrics.get("objects_optimized") or {}
        timings = metrics.get("timings") or {}
        comparison = result["output"]["comparison"] or {}
        output = "yes" if comparison.get("match") else "no"
        indirect = "%s (%s/%s)" % (
            initial.get("indirect_edges", "?"),
            initial.get("resolved_indirect_edges", "?"),
            initial.get("exact_indirect_edges", "?"),
        )
        devirt = "%d sites / %d targets" % (
            apply_initial.get("transformed_call_sites", 0),
            apply_initial.get("target_edges", 0),
        )
        if runtime.get("baseline") and runtime.get("optimized"):
            runtime_text = "%s / %s (%s)" % (
                fmt_ms(runtime["baseline"]["median"]),
                fmt_ms(runtime["optimized"]["median"]),
                fmt_ratio(runtime.get("speedup_median")),
            )
            if not runtime.get("runtime_meaningful"):
                runtime_text += "*"
        else:
            runtime_text = "n/a"
        lines.append(
            "| %s | %d | %s | %s | %s | %d | %s | %d | %s | %d -> %d | "
            "%s / %s | %s | %s / %s |"
            % (
                result["program"],
                metrics.get("tu_count", 0),
                result["status"],
                output,
                indirect,
                initial.get("cross_module_indirect_target_edges", 0),
                devirt,
                import_result.get("functions", 0),
                post.get("indirect_edges", "?"),
                cir_initial.get("ops", 0),
                cir_final.get("ops", 0),
                fmt_bytes(objects_baseline.get("text_bytes")),
                fmt_bytes(objects_optimized.get("text_bytes")),
                runtime_text,
                fmt_seconds(timings.get("baseline_build_seconds")),
                fmt_seconds(timings.get("optimized_build_seconds")),
            )
        )
    lines.append("")
    lines.append(
        "`*` runtime below 10ms per run; timing is recorded but not treated "
        "as optimization evidence. `text` is the sum of `.text` sections of "
        "the per-TU object files (`llvm-size`). CIR ops are an estimate from "
        "the textual CIR operation lines."
    )
    lines.append("")
    lines.append("## Observations")
    lines.append("")
    any_observations = False
    for result in results["programs"]:
        observations = observations_for(result)
        if not observations:
            continue
        any_observations = True
        lines.append("### %s" % result["program"])
        lines.append("")
        for observation in observations:
            lines.append("- " + observation)
        lines.append("")
    if not any_observations:
        lines.append("No derived observations.")
        lines.append("")
    lines.append("## Triage")
    lines.append("")
    any_triage = False
    for result in results["programs"]:
        if not result["errors"] and not result["warnings"]:
            continue
        any_triage = True
        lines.append("### %s" % result["program"])
        lines.append("")
        for error in result["errors"]:
            any_triage = True
            lines.append(
                "- **error** `%s` (%s): rc=%s%s"
                % (
                    error.get("stage", "?"),
                    error.get("module", "?"),
                    error.get("returncode", "?"),
                    (
                        "; " + error.get("error", "")
                        if error.get("error")
                        else ""
                    ),
                )
            )
            if error.get("stderr_tail"):
                lines.append("")
                lines.append("  ```")
                lines.append(error["stderr_tail"].strip()[:1200])
                lines.append("  ```")
            if error.get("first_diff"):
                lines.append(
                    "  first diff: %s"
                    % json.dumps(error["first_diff"], ensure_ascii=False)
                )
        for warning in result["warnings"]:
            any_triage = True
            lines.append(
                "- **warning** `%s` (%s): rc=%s"
                % (
                    warning.get("stage", "?"),
                    warning.get("module", "?"),
                    warning.get("returncode", "?"),
                )
            )
            if warning.get("stderr_tail"):
                lines.append("")
                lines.append("  ```")
                lines.append(warning["stderr_tail"].strip()[:1200])
                lines.append("  ```")
        lines.append("")
    if not any_triage:
        lines.append("No pipeline failures or warnings.")
        lines.append("")
    lines.append("## Per-program details")
    lines.append("")
    for result in results["programs"]:
        metrics = result["metrics"]
        lines.append("### %s" % result["program"])
        lines.append("")
        lines.append("- Status: **%s**" % result["status"])
        lines.append("- Root: `%s`" % result["root"])
        lines.append("- TUs: %d" % metrics.get("tu_count", 0))
        lines.append(
            "- Run args: `%s`"
            % json.dumps(
                result.get("config", {}).get("run_args", []),
                ensure_ascii=False,
            )
        )
        input_info = result.get("config", {}).get("input")
        if input_info:
            lines.append(
                "- Input: `%s`, %s, sha256 `%s`"
                % (
                    input_info.get("name"),
                    fmt_bytes(input_info.get("size")),
                    input_info.get("sha256"),
                )
            )
        comparison = result["output"].get("comparison") or {}
        lines.append(
            "- Output: match=%s, mode=%s, normalization=%s, raw_equal=%s"
            % (
                "yes" if comparison.get("match") else "no",
                comparison.get("mode", "n/a"),
                json.dumps(comparison.get("normalization", [])),
                "yes" if comparison.get("raw_equal") else "no",
            )
        )
        initial = metrics.get("index_initial") or {}
        after_apply = metrics.get("index_after_apply") or {}
        post = metrics.get("index_post") or {}
        apply_initial = metrics.get("apply_initial") or {}
        apply_post = metrics.get("apply_post") or {}
        import_result = metrics.get("import") or {}
        internalize = metrics.get("internalize") or {}
        lines.append(
            "- Index initial: %d modules, %d direct edges, %d indirect "
            "edges; resolved %d, exact %d, cross-TU target edges %d"
            % (
                initial.get("modules", 0),
                initial.get("direct_edges", 0),
                initial.get("indirect_edges", 0),
                initial.get("resolved_indirect_edges", 0),
                initial.get("exact_indirect_edges", 0),
                initial.get("cross_module_indirect_target_edges", 0),
            )
        )
        lines.append(
            "- Apply initial: %d direct, %d guarded, %d switch, %d promoted, "
            "%d skipped; %d target edges; skipped reasons %s"
            % (
                apply_initial.get("direct", 0),
                apply_initial.get("guarded", 0),
                apply_initial.get("switch", 0),
                apply_initial.get("promoted", 0),
                apply_initial.get("skipped", 0),
                apply_initial.get("target_edges", 0),
                json.dumps(
                    apply_initial.get("skipped_reasons", {}),
                    sort_keys=True,
                ),
            )
        )
        lines.append(
            "- After-apply index: %d cross-module direct edges, %d import "
            "candidates (%s), %d rejected (%s)"
            % (
                after_apply.get("cross_module_direct_edges", 0),
                after_apply.get("import_candidates", 0),
                ", ".join(after_apply.get("import_candidate_functions", []))
                or "none",
                after_apply.get("import_rejections", 0),
                json.dumps(
                    after_apply.get("import_rejection_reasons", {}),
                    sort_keys=True,
                ),
            )
        )
        lines.append(
            "- Import/inline: %d function(s), %d global(s), %d redirected "
            "call(s)"
            % (
                import_result.get("functions", 0),
                import_result.get("globals", 0),
                import_result.get("redirected_calls", 0),
            )
        )
        if import_result.get("imported_functions"):
            imported = [
                "%s <- %s" % (entry.get("name"), entry.get("source_module"))
                for entry in import_result["imported_functions"][:20]
            ]
            lines.append("- Imported: " + ", ".join(imported))
        lines.append(
            "- Apply post: %d direct, %d guarded, %d switch, %d promoted, "
            "%d skipped; %d target edges"
            % (
                apply_post.get("direct", 0),
                apply_post.get("guarded", 0),
                apply_post.get("switch", 0),
                apply_post.get("promoted", 0),
                apply_post.get("skipped", 0),
                apply_post.get("target_edges", 0),
            )
        )
        internalized_names = [
            entry.get("name")
            for entry in internalize.get("internalized") or []
            if entry.get("name")
        ]
        lines.append(
            "- Index post: %d indirect edges, %d resolved, %d exact; %d "
            "internalize candidates (%s)"
            % (
                post.get("indirect_edges", 0),
                post.get("resolved_indirect_edges", 0),
                post.get("exact_indirect_edges", 0),
                internalize.get("functions", 0) + internalize.get("globals", 0),
                ", ".join(internalized_names[:10]) or "none",
            )
        )
        cir_initial = metrics.get("cir_initial") or {}
        cir_final = metrics.get("cir_final") or {}
        lines.append(
            "- CIR: %d -> %d ops, %d -> %d indirect call ops, %d -> %d "
            "import markers"
            % (
                cir_initial.get("ops", 0),
                cir_final.get("ops", 0),
                cir_initial.get("indirect_call_ops", 0),
                cir_final.get("indirect_call_ops", 0),
                cir_initial.get("import_markers", 0),
                cir_final.get("import_markers", 0),
            )
        )
        objects_baseline = metrics.get("objects_baseline") or {}
        objects_optimized = metrics.get("objects_optimized") or {}
        lines.append(
            "- Object text: %s native -> %s CIR; file bytes: %s -> %s"
            % (
                fmt_bytes(objects_baseline.get("text_bytes")),
                fmt_bytes(objects_optimized.get("text_bytes")),
                fmt_bytes(objects_baseline.get("file_bytes")),
                fmt_bytes(objects_optimized.get("file_bytes")),
            )
        )
        if result["output"]["baseline"] and result["output"]["optimized"]:
            runtime = metrics.get("runtime") or {}
            lines.append(
                "- Runtime: native %s, CIR %s, speedup %s; repeats %d%s"
                % (
                    fmt_ms((runtime.get("baseline") or {}).get("median")),
                    fmt_ms((runtime.get("optimized") or {}).get("median")),
                    fmt_ratio(runtime.get("speedup_median")),
                    runtime.get("repeats", 0),
                    (
                        " (below 10ms, noisy)"
                        if not runtime.get("runtime_meaningful")
                        else ""
                    ),
                )
            )
        timings = metrics.get("timings") or {}
        lines.append(
            "- Build: native %s, CIR pipeline %s (%s)"
            % (
                fmt_seconds(timings.get("baseline_build_seconds")),
                fmt_seconds(timings.get("optimized_build_seconds")),
                fmt_ratio(timings.get("optimized_over_baseline_build")),
            )
        )
        lines.append("- Workspace: `%s`" % result["workspace"])
        lines.append("")
    lines.append("## Artifacts")
    lines.append("")
    lines.append("- JSON: `%s`" % results["paths"]["results_json"])
    lines.append("- Report: `%s`" % results["paths"]["report_md"])
    lines.append("- Per-program stage logs and CIR: under each workspace")
    lines.append("")
    return "\n".join(lines)


def parse_arguments(argv):
    parser = argparse.ArgumentParser(
        description="Run the CIR cross-module pipeline on real multi-TU programs"
    )
    parser.add_argument("--build-dir", default=DEFAULT_BUILD_DIR)
    parser.add_argument("--programs", default=DEFAULT_PROGRAMS)
    parser.add_argument("--bench-dir", default=None)
    parser.add_argument("--out", default=DEFAULT_OUT)
    parser.add_argument("--only", default=None)
    parser.add_argument("--triple", default=None)
    parser.add_argument("--target-cpu", default=None)
    parser.add_argument("--tune-cpu", default=None)
    parser.add_argument("--inline-threshold", type=int, default=40)
    parser.add_argument("--hot-inline-threshold", type=int, default=0)
    parser.add_argument("--hot-closure-budget", type=int, default=1000)
    parser.add_argument("--inlining-threshold", type=int, default=100)
    parser.add_argument("--import-budget", type=int, default=5000)
    parser.add_argument(
        "--import",
        dest="enable_import",
        action="store_true",
        help="Enable cross-module import + inlining (default: devirtualize only)",
    )
    parser.add_argument(
        "--import-mode",
        choices=("profit", "all"),
        default="profit",
        help="Import profitability model used with --import (default: profit)",
    )
    parser.add_argument(
        "--import-max-closure-ops",
        type=int,
        default=200,
        help="Profit mode: maximum local closure size per import root",
    )
    parser.add_argument(
        "--import-min-calls",
        type=int,
        default=1000,
        help="Profit mode with --profile: minimum call count for an import root",
    )
    parser.add_argument(
        "--devirt-max-guarded-targets",
        type=int,
        default=None,
        help="Skip multi-target devirtualization above this many targets "
        "(default: 1 without --import, unlimited with --import)",
    )
    parser.add_argument(
        "--promote-virtual",
        action="store_true",
        help="Emit closed-world guarded promotion plans for virtual calls",
    )
    parser.add_argument(
        "--max-promotion-targets",
        type=int,
        default=1,
        help="Maximum closed-world virtual targets per promoted call",
    )
    parser.add_argument(
        "--hidden-visibility",
        action="store_true",
        help="Add -fvisibility=hidden to both native and CIR builds",
    )
    parser.add_argument("--profile-dir", default=None)
    parser.add_argument(
        "--skip-import",
        action="store_true",
        help="Explicitly disable import (the default; kept for compatibility)",
    )
    parser.add_argument("--tool-timeout", type=int, default=300)
    parser.add_argument("--timeout", type=int, default=None)
    parser.add_argument("--repeats", type=int, default=None)
    parser.add_argument(
        "--pin-cpu",
        type=int,
        default=None,
        help="Run timed binaries under `taskset -c <cpu>` to reduce WSL2 "
        "migration noise",
    )
    parser.add_argument("--keep", action="store_true")
    parser.add_argument("--version", action="store_true")
    return parser.parse_args(argv)


def main(argv=None):
    args = parse_arguments(argv)
    if args.version:
        print("cir-lto-scale 1")
        return 0
    if args.inline_threshold <= 0:
        print("error: --inline-threshold must be positive", file=sys.stderr)
        return 2
    if args.inlining_threshold <= 0:
        print(
            "error: --inlining-threshold must be positive",
            file=sys.stderr,
        )
        return 2
    if args.hot_inline_threshold < 0:
        print(
            "error: --hot-inline-threshold must be non-negative",
            file=sys.stderr,
        )
        return 2
    if args.hot_closure_budget < 0:
        print(
            "error: --hot-closure-budget must be non-negative",
            file=sys.stderr,
        )
        return 2
    if args.profile_dir and not os.path.isdir(args.profile_dir):
        print(
            "error: --profile-dir not found: %s" % args.profile_dir,
            file=sys.stderr,
        )
        return 2
    if args.import_budget < 0:
        print("error: --import-budget must be non-negative", file=sys.stderr)
        return 2
    if args.import_max_closure_ops < 0:
        print(
            "error: --import-max-closure-ops must be non-negative",
            file=sys.stderr,
        )
        return 2
    if args.import_min_calls < 0:
        print(
            "error: --import-min-calls must be non-negative",
            file=sys.stderr,
        )
        return 2
    if (
        args.devirt_max_guarded_targets is not None
        and args.devirt_max_guarded_targets < 0
    ):
        print(
            "error: --devirt-max-guarded-targets must be non-negative",
            file=sys.stderr,
        )
        return 2
    if args.max_promotion_targets < 0:
        print(
            "error: --max-promotion-targets must be non-negative",
            file=sys.stderr,
        )
        return 2
    if args.skip_import and args.enable_import:
        print(
            "error: --import and --skip-import are mutually exclusive",
            file=sys.stderr,
        )
        return 2
    if args.tool_timeout <= 0:
        print("error: --tool-timeout must be positive", file=sys.stderr)
        return 2
    if args.timeout is not None and args.timeout <= 0:
        print("error: --timeout must be positive", file=sys.stderr)
        return 2
    if args.repeats is not None and args.repeats <= 0:
        print("error: --repeats must be positive", file=sys.stderr)
        return 2
    if args.pin_cpu is not None:
        if args.pin_cpu < 0:
            print("error: --pin-cpu must be non-negative", file=sys.stderr)
            return 2
        if not shutil.which("taskset"):
            print(
                "error: --pin-cpu requested but taskset is not available",
                file=sys.stderr,
            )
            return 2

    manifest = read_json(args.programs)
    if not isinstance(manifest, dict):
        print(
            "error: cannot read programs manifest: %s" % args.programs,
            file=sys.stderr,
        )
        return 2
    programs = manifest.get("programs") or []
    if not programs:
        print("error: programs manifest has no programs", file=sys.stderr)
        return 2
    bench_dir = (
        args.bench_dir
        or manifest.get("default_bench_dir")
        or DEFAULT_BENCH_DIR
    )
    bench_dir = os.path.abspath(bench_dir)
    if not os.path.isdir(bench_dir):
        print("error: benchmark directory not found: %s" % bench_dir, file=sys.stderr)
        return 2

    selected = None
    if args.only:
        selected = {item.strip() for item in args.only.split(",") if item.strip()}
        known = {program.get("name") for program in programs}
        unknown = sorted(selected - known)
        if unknown:
            print(
                "error: unknown program(s) in --only: %s" % ", ".join(unknown),
                file=sys.stderr,
            )
            return 2
    programs = [
        program
        for program in programs
        if selected is None or program.get("name") in selected
    ]
    if not programs:
        print("error: no programs selected", file=sys.stderr)
        return 2

    for program in programs:
        missing = []
        root = os.path.join(bench_dir, program.get("root", ""))
        if not os.path.isdir(root):
            missing.append(root)
        for source in program.get("sources") or []:
            path = os.path.join(root, source)
            if not os.path.isfile(path):
                missing.append(path)
        if missing:
            print(
                "error: program %s has missing inputs: %s"
                % (program.get("name"), ", ".join(missing)),
                file=sys.stderr,
            )
            return 2
        mode = (program.get("compare") or {}).get("mode", "exact")
        if mode not in ("exact", "numeric", "bytes"):
            print(
                "error: program %s has unknown compare mode %s"
                % (program.get("name"), mode),
                file=sys.stderr,
            )
            return 2
        if mode == "bytes" and program.get("normalize"):
            print(
                "error: program %s uses byte comparison with text "
                "normalization" % program.get("name"),
                file=sys.stderr,
            )
            return 2
        if program.get("stdin") and not program.get("generate_input"):
            print(
                "error: program %s sets stdin without generate_input"
                % program.get("name"),
                file=sys.stderr,
            )
            return 2
        generated = program.get("generate_input")
        if generated and int(generated.get("size", 0)) <= 0:
            print(
                "error: program %s has non-positive generate_input.size"
                % program.get("name"),
                file=sys.stderr,
            )
            return 2

    clang = os.path.join(args.build_dir, "bin", "clang")
    cir_opt = os.path.join(args.build_dir, "bin", "cir-opt")
    cir_lto_index = os.path.join(args.build_dir, "bin", "cir-lto-index")
    llvm_size = os.path.join(args.build_dir, "bin", "llvm-size")
    for tool, label in (
        (clang, "clang"),
        (cir_opt, "cir-opt"),
        (cir_lto_index, "cir-lto-index"),
    ):
        if not os.path.isfile(tool) or not os.access(tool, os.X_OK):
            print("error: %s not found: %s" % (label, tool), file=sys.stderr)
            return 2
    if not os.path.isfile(llvm_size):
        llvm_size = None

    env = os.environ.copy()
    env["LC_ALL"] = "C"
    env["TZ"] = "UTC"

    resource_result = run_command([clang, "-print-resource-dir"], env=env)
    if resource_result["returncode"] != 0:
        print(
            "error: clang -print-resource-dir failed: %s"
            % decode_tail(resource_result["stderr"]),
            file=sys.stderr,
        )
        return 2
    resource_dir = decode(resource_result["stdout"]).strip()
    triple = args.triple
    if not triple:
        triple_result = run_command([clang, "-dumpmachine"], env=env)
        if triple_result["returncode"] != 0:
            print(
                "error: clang -dumpmachine failed: %s"
                % decode_tail(triple_result["stderr"]),
                file=sys.stderr,
            )
            return 2
        triple = decode(triple_result["stdout"]).strip()
    system_includes = discover_system_includes(resource_dir)
    target_flags = discover_target_flags(clang, triple, env)
    if args.target_cpu:
        target_flags = [
            flag
            for index, flag in enumerate(target_flags)
            if not (
                flag in ("-target-cpu", "-tune-cpu")
                or (index > 0 and target_flags[index - 1]
                    in ("-target-cpu", "-tune-cpu"))
            )
        ]
        target_flags.extend(["-target-cpu", args.target_cpu])
    if args.tune_cpu:
        target_flags = [
            flag
            for index, flag in enumerate(target_flags)
            if not (
                flag == "-tune-cpu"
                or (index > 0 and target_flags[index - 1] == "-tune-cpu")
            )
        ]
        target_flags.extend(["-tune-cpu", args.tune_cpu])

    out_dir = os.path.abspath(args.out)
    if os.path.exists(out_dir) and not args.keep:
        shutil.rmtree(out_dir)
    ensure_directory(out_dir)

    command = [sys.executable, os.path.abspath(__file__)] + list(
        argv if argv is not None else sys.argv[1:]
    )
    clang_version_result = run_command([clang, "--version"], env=env)
    clang_version = (
        decode(clang_version_result["stdout"]).splitlines()[0]
        if clang_version_result["returncode"] == 0
        and decode(clang_version_result["stdout"]).splitlines()
        else "unknown"
    )
    git_result = run_command(
        ["git", "-C", "/home/medicalwealth/llvm-project", "rev-parse", "HEAD"],
        env=env,
    )
    git_rev = (
        decode(git_result["stdout"]).strip()
        if git_result["returncode"] == 0
        else None
    )
    ctx = {
        "clang": clang,
        "cir_opt": cir_opt,
        "cir_lto_index": cir_lto_index,
        "llvm_size": llvm_size,
        "resource_dir": resource_dir,
        "system_includes": system_includes,
        "triple": triple,
        "target_flags": target_flags,
        "bench_dir": bench_dir,
        "out_dir": out_dir,
        "inline_threshold": args.inline_threshold,
        "hot_inline_threshold": args.hot_inline_threshold,
        "hot_closure_budget": args.hot_closure_budget,
        "inlining_threshold": args.inlining_threshold,
        "import_budget": args.import_budget,
        "import_mode": args.import_mode,
        "import_max_closure_ops": args.import_max_closure_ops,
        "import_min_calls": args.import_min_calls,
        "devirt_max_guarded_targets": (
            args.devirt_max_guarded_targets
            if args.devirt_max_guarded_targets is not None
            else (0 if args.enable_import else 1)
        ),
        "promote_virtual": args.promote_virtual,
        "max_promotion_targets": args.max_promotion_targets,
        "hidden_visibility": args.hidden_visibility,
        "profile_dir": os.path.abspath(args.profile_dir)
        if args.profile_dir
        else None,
        "skip_import": not args.enable_import,
        "manifest_dir": os.path.dirname(os.path.abspath(args.programs)),
        "tool_timeout": args.tool_timeout,
        "run_timeout_override": args.timeout,
        "repeats_override": args.repeats,
        "pin_cpu": args.pin_cpu,
        "env": env,
    }

    started = time.perf_counter()
    results = []
    for program in programs:
        try:
            results.append(run_program(program, ctx))
        except Exception as exc:  # Keep other programs running.
            name = program.get("name", "?")
            log("%s: harness exception: %s" % (name, exc))
            results.append(
                {
                    "program": name,
                    "description": program.get("description", ""),
                    "status": "fail",
                    "root": os.path.abspath(
                        os.path.join(bench_dir, program.get("root", ""))
                    ),
                    "sources": program.get("sources") or [],
                    "source_labels": {},
                    "config": {},
                    "metrics": {},
                    "output": {
                        "baseline": None,
                        "optimized": None,
                        "comparison": None,
                    },
                    "errors": [
                        {
                            "stage": "harness",
                            "module": "<program>",
                            "error": "%s: %s" % (type(exc).__name__, exc),
                        }
                    ],
                    "warnings": [],
                    "stages": {},
                    "workspace": os.path.join(out_dir, name),
                }
            )
    elapsed = time.perf_counter() - started

    passed = sum(1 for result in results if result["status"] == "pass")
    passed_with_warnings = sum(
        1 for result in results if result["status"] == "pass_with_warnings"
    )
    failed = sum(1 for result in results if result["status"] == "fail")
    totals = {
        "tu_count": sum(
            result["metrics"].get("tu_count", 0) for result in results
        ),
        "initial_indirect_edges": sum(
            (result["metrics"].get("index_initial") or {}).get(
                "indirect_edges", 0
            )
            for result in results
        ),
        "initial_cross_module_targets": sum(
            (result["metrics"].get("index_initial") or {}).get(
                "cross_module_indirect_target_edges", 0
            )
            for result in results
        ),
        "devirtualized_call_sites": sum(
            (result["metrics"].get("apply_initial") or {}).get(
                "transformed_call_sites", 0
            )
            for result in results
        ),
        "devirtualized_target_edges": sum(
            (result["metrics"].get("apply_initial") or {}).get(
                "target_edges", 0
            )
            for result in results
        ),
        "imported_functions": sum(
            (result["metrics"].get("import") or {}).get("functions", 0)
            for result in results
        ),
        "imported_globals": sum(
            (result["metrics"].get("import") or {}).get("globals", 0)
            for result in results
        ),
        "redirected_calls": sum(
            (result["metrics"].get("import") or {}).get(
                "redirected_calls", 0
            )
            for result in results
        ),
        "internalized_functions": sum(
            (result["metrics"].get("internalize") or {}).get("functions", 0)
            for result in results
        ),
        "cir_ops_initial": sum(
            (result["metrics"].get("cir_initial") or {}).get("ops", 0)
            for result in results
        ),
        "cir_ops_final": sum(
            (result["metrics"].get("cir_final") or {}).get("ops", 0)
            for result in results
        ),
        "baseline_build_seconds": round(
            sum(
                (result["metrics"].get("timings") or {}).get(
                    "baseline_build_seconds", 0.0
                )
                for result in results
            ),
            4,
        ),
        "optimized_build_seconds": round(
            sum(
                (result["metrics"].get("timings") or {}).get(
                    "optimized_build_seconds", 0.0
                )
                for result in results
            ),
            4,
        ),
        "wall_seconds": round(elapsed, 4),
    }
    results_doc = {
        "schema": "cir-lto-scale-results",
        "schema_version": 1,
        "generated_at": utc_now(),
        "host": {
            "platform": platform.platform(),
            "cpu_count": os.cpu_count(),
            "python": sys.version.split()[0],
            "git_revision": git_rev,
        },
        "config": {
            "command": command,
            "build_dir": os.path.abspath(args.build_dir),
            "bench_dir": bench_dir,
            "programs_manifest": os.path.abspath(args.programs),
            "out_dir": out_dir,
            "triple": triple,
            "target_flags": target_flags,
            "resource_dir": resource_dir,
            "system_includes": system_includes,
            "clang_version": clang_version,
            "inline_threshold": args.inline_threshold,
            "hot_inline_threshold": args.hot_inline_threshold,
            "hot_closure_budget": args.hot_closure_budget,
            "inlining_threshold": args.inlining_threshold,
            "import_budget": args.import_budget,
            "import_mode": args.import_mode,
            "import_max_closure_ops": args.import_max_closure_ops,
            "import_min_calls": args.import_min_calls,
            "devirt_max_guarded_targets": (
                args.devirt_max_guarded_targets
                if args.devirt_max_guarded_targets is not None
                else (0 if args.enable_import else 1)
            ),
            "promote_virtual": args.promote_virtual,
            "max_promotion_targets": args.max_promotion_targets,
            "hidden_visibility": args.hidden_visibility,
                "profile_dir": os.path.abspath(args.profile_dir)
            if args.profile_dir
            else None,
            "import_enabled": args.enable_import and not args.skip_import,
            "skip_import": not args.enable_import,
            "tool_timeout": args.tool_timeout,
            "run_timeout_override": args.timeout,
            "repeats_override": args.repeats,
            "pin_cpu": args.pin_cpu,
        },
        "summary": {
            "programs": len(results),
            "passed": passed,
            "passed_with_warnings": passed_with_warnings,
            "failed": failed,
        },
        "totals": totals,
        "programs": results,
        "paths": {
            "results_json": os.path.join(out_dir, "results.json"),
            "report_md": os.path.join(out_dir, "report.md"),
        },
    }
    write_json(results_doc["paths"]["results_json"], results_doc)
    report = render_report(results_doc)
    with open(results_doc["paths"]["report_md"], "w", encoding="utf-8") as stream:
        stream.write(report)
        if not report.endswith("\n"):
            stream.write("\n")

    print("")
    for result in results:
        print(
            "%-20s %-18s TUs=%-2d imports=%-2d initial_indirect=%s "
            "final_indirect=%s"
            % (
                result["program"],
                result["status"],
                result["metrics"].get("tu_count", 0),
                (result["metrics"].get("import") or {}).get("functions", 0),
                (result["metrics"].get("index_initial") or {}).get(
                    "indirect_edges", "n/a"
                ),
                (result["metrics"].get("index_post") or {}).get(
                    "indirect_edges", "n/a"
                ),
            )
        )
    print("")
    print("Passed: %d, pass with warnings: %d, failed: %d" % (
        passed,
        passed_with_warnings,
        failed,
    ))
    print("Results: %s" % results_doc["paths"]["results_json"])
    print("Report:  %s" % results_doc["paths"]["report_md"])
    return 0 if failed == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
