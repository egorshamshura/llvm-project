#!/usr/bin/env python3
"""Build and time a native LTO baseline for the scale program manifests.

The main scale harness compares native separate compilation with the CIR
pipeline. This helper builds the fair native-LTO reference: per-TU bitcode,
`llvm-link`, `opt -O2`, `llc -relocation-model=pic`, then a normal PIE link.
It interleaves baseline/LTO runs exactly like the CIR harness and uses the
same generated inputs.
"""

import argparse
import json
import os
import shutil
import sys
import time

import run_scale as scale


SCRIPT_DIR = os.path.dirname(os.path.abspath(__file__))
DEFAULT_BUILD_DIR = os.path.abspath(
    os.path.join(SCRIPT_DIR, "..", "..", "..", "build")
)
DEFAULT_PROGRAMS = os.path.join(SCRIPT_DIR, "programs-production.json")
DEFAULT_OUT = os.path.join(SCRIPT_DIR, "out", "native-lto")


def tail(path):
    if not os.path.isfile(path):
        return ""
    with open(path, "r", encoding="utf-8", errors="replace") as stream:
        return stream.read()[-2000:]


def fail(message):
    print("error: %s" % message, file=sys.stderr)
    return None


def build_program(program, args, ctx, workspace):
    name = program["name"]
    root = os.path.abspath(os.path.join(ctx["bench_dir"], program["root"]))
    sources = [os.path.join(root, source) for source in program["sources"]]
    include_flags = ["-I", root]
    for directory in program.get("include_dirs", []):
        include_flags.extend(["-I", os.path.join(root, directory)])
    cflags = program.get("cflags", [])
    log_dir = os.path.join(workspace, "logs")
    obj_dir = os.path.join(workspace, "objects")
    bc_dir = os.path.join(workspace, "bitcode")
    bin_dir = os.path.join(workspace, "bin")
    run_dir = os.path.join(workspace, "run")
    for directory in (log_dir, obj_dir, bc_dir, bin_dir, run_dir):
        scale.ensure_directory(directory)

    input_info = None
    stdin_path = None
    generated = program.get("generate_input")
    if generated:
        stdin_path = os.path.join(run_dir, generated["name"])
        input_info = scale.write_generated_input(stdin_path, generated)
    elif program.get("stdin"):
        stdin_path = os.path.abspath(os.path.join(root, program["stdin"]))

    objects = []
    bitcodes = []
    errors = []
    for index, source in enumerate(sources):
        stem = "tu_%02d_%s" % (
            index,
            os.path.splitext(os.path.basename(source))[0],
        )
        obj = os.path.join(obj_dir, stem + ".o")
        bc = os.path.join(bc_dir, stem + ".bc")
        single = (
            [ctx["clang"], "-O2", "-fno-color-diagnostics"]
            + include_flags
            + cflags
        )
        object_result = scale.run_command(
            single + ["-c", source, "-o", obj],
            timeout=args.tool_timeout,
            env=ctx["env"],
        )
        if object_result["returncode"] != 0:
            errors.append(
                {
                    "stage": "baseline_compile",
                    "module": stem,
                    "error": scale.decode_tail(object_result["stderr"]),
                }
            )
            continue
        objects.append(obj)
        bitcode_result = scale.run_command(
            single + ["-emit-llvm", "-c", source, "-o", bc],
            timeout=args.tool_timeout,
            env=ctx["env"],
        )
        if bitcode_result["returncode"] != 0:
            errors.append(
                {
                    "stage": "bitcode_compile",
                    "module": stem,
                    "error": scale.decode_tail(bitcode_result["stderr"]),
                }
            )
            continue
        bitcodes.append(bc)

    baseline = os.path.join(bin_dir, "baseline")
    lto_binary = os.path.join(bin_dir, "lto")
    if len(objects) != len(sources):
        errors.append({"stage": "baseline_link", "error": "missing objects"})
    else:
        result = scale.run_command(
            [ctx["clang"], "-fno-color-diagnostics"]
            + objects
            + program.get("link_flags", [])
            + ["-o", baseline],
            timeout=args.tool_timeout,
            env=ctx["env"],
        )
        if result["returncode"] != 0:
            errors.append(
                {
                    "stage": "baseline_link",
                    "error": scale.decode_tail(result["stderr"]),
                }
            )

    combined = os.path.join(workspace, "combined.bc")
    optimized_bc = os.path.join(workspace, "combined.opt.bc")
    lto_obj = os.path.join(workspace, "combined.o")
    if len(bitcodes) != len(sources):
        errors.append({"stage": "link_bitcode", "error": "missing bitcode"})
    else:
        result = scale.run_command(
            [ctx["llvm_link"]] + bitcodes + ["-o", combined],
            timeout=args.tool_timeout,
            env=ctx["env"],
        )
        if result["returncode"] != 0:
            errors.append(
                {
                    "stage": "link_bitcode",
                    "error": scale.decode_tail(result["stderr"]),
                }
            )
        else:
            result = scale.run_command(
                [ctx["opt"], "-O2", combined, "-o", optimized_bc],
                timeout=args.tool_timeout,
                env=ctx["env"],
            )
            if result["returncode"] != 0:
                errors.append(
                    {
                        "stage": "opt",
                        "error": scale.decode_tail(result["stderr"]),
                    }
                )
            else:
                result = scale.run_command(
                    [
                        ctx["llc"],
                        "-relocation-model=pic",
                        "-filetype=obj",
                        optimized_bc,
                        "-o",
                        lto_obj,
                    ],
                    timeout=args.tool_timeout,
                    env=ctx["env"],
                )
                if result["returncode"] != 0:
                    errors.append(
                        {
                            "stage": "llc",
                            "error": scale.decode_tail(result["stderr"]),
                        }
                    )
                else:
                    result = scale.run_command(
                        [ctx["clang"], "-fno-color-diagnostics"]
                        + [lto_obj]
                        + program.get("link_flags", [])
                        + ["-o", lto_binary],
                        timeout=args.tool_timeout,
                        env=ctx["env"],
                    )
                    if result["returncode"] != 0:
                        errors.append(
                            {
                                "stage": "lto_link",
                                "error": scale.decode_tail(result["stderr"]),
                            }
                        )

    run_args = [str(item) for item in program.get("run_args", [])]
    timeout = args.timeout or program.get("timeout", 300)
    output = {}
    captured = {}
    comparison = None
    for kind, binary in (("baseline", baseline), ("lto", lto_binary)):
        if not os.path.isfile(binary):
            output[kind] = None
            continue
        result = scale.run_command(
            [binary] + run_args,
            cwd=run_dir,
            timeout=timeout,
            capture=True,
            env=ctx["env"],
            stdin_path=stdin_path,
        )
        stdout = scale.as_bytes(result.get("stdout"))
        captured[kind] = stdout
        output[kind] = {
            "returncode": result["returncode"],
            "stdout_bytes": len(stdout),
            "stderr": scale.decode_tail(result.get("stderr")),
        }
        with open(os.path.join(log_dir, kind + ".stdout"), "wb") as stream:
            stream.write(stdout)
    if "baseline" in captured and "lto" in captured:
        compare_config = program.get("compare") or {}
        if compare_config.get("mode") == "bytes":
            comparison = scale.compare_bytes(
                captured["baseline"], captured["lto"]
            )
        else:
            comparison = scale.compare_texts(
                scale.decode(captured["baseline"]),
                scale.decode(captured["lto"]),
                compare_config,
            )

    timing = None
    if os.path.isfile(baseline) and os.path.isfile(lto_binary):
        pairs = []
        for repeat in range(args.repeats):
            order = [("baseline", baseline), ("lto", lto_binary)]
            if repeat % 2:
                order.reverse()
            pair = {}
            for kind, binary in order:
                command = [binary] + run_args
                if args.pin_cpu is not None:
                    command = ["taskset", "-c", str(args.pin_cpu)] + command
                result = scale.run_command(
                    command,
                    cwd=run_dir,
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
        expected_exit = int(program.get("expected_exit_code", 0))
        baseline_times = [
            pair["baseline"]["seconds"]
            for pair in pairs
            if pair["baseline"]["returncode"] == expected_exit
            and not pair["baseline"]["timed_out"]
        ]
        lto_times = [
            pair["lto"]["seconds"]
            for pair in pairs
            if pair["lto"]["returncode"] == expected_exit
            and not pair["lto"]["timed_out"]
        ]
        baseline_stats = scale.timing_stats(baseline_times)
        lto_stats = scale.timing_stats(lto_times)
        speedup = None
        if baseline_stats and lto_stats and lto_stats["median"] > 0:
            speedup = baseline_stats["median"] / lto_stats["median"]
        timing = {
            "repeats": args.repeats,
            "pairs": pairs,
            "baseline": baseline_stats,
            "lto": lto_stats,
            "speedup_median": speedup,
            "runtime_meaningful": bool(
                baseline_stats
                and lto_stats
                and min(
                    baseline_stats["median"], lto_stats["median"]
                )
                >= 0.01
            ),
        }

    def sizes(paths):
        if not ctx["llvm_size"]:
            return None
        result = scale.run_command(
            [ctx["llvm_size"]] + paths, timeout=args.tool_timeout, env=ctx["env"]
        )
        if result["returncode"] != 0:
            return None
        metrics = {"files": len(paths), "text_bytes": 0}
        for line in scale.decode(result["stdout"]).splitlines()[1:]:
            fields = line.split()
            if len(fields) >= 4:
                try:
                    metrics["text_bytes"] += int(fields[0], 10)
                except ValueError:
                    pass
        return metrics

    return {
        "program": name,
        "status": "pass" if not errors else "fail",
        "input": input_info,
        "output": output,
        "comparison": comparison,
        "runtime": timing,
        "bytes": {
            "baseline_objects": sizes(objects) if objects else None,
            "lto_object": sizes([lto_obj]) if os.path.isfile(lto_obj) else None,
        },
        "errors": errors,
        "workspace": workspace,
    }


def parse_arguments(argv):
    parser = argparse.ArgumentParser(
        description="Build and time a native LTO baseline"
    )
    parser.add_argument("--build-dir", default=DEFAULT_BUILD_DIR)
    parser.add_argument("--programs", default=DEFAULT_PROGRAMS)
    parser.add_argument("--bench-dir", default=None)
    parser.add_argument("--out", default=DEFAULT_OUT)
    parser.add_argument("--only", default=None)
    parser.add_argument("--repeats", type=int, default=9)
    parser.add_argument("--pin-cpu", type=int, default=None)
    parser.add_argument("--tool-timeout", type=int, default=300)
    parser.add_argument("--timeout", type=int, default=None)
    return parser.parse_args(argv)


def main(argv=None):
    args = parse_arguments(argv)
    if args.repeats <= 0:
        print("error: --repeats must be positive", file=sys.stderr)
        return 2
    manifest = scale.read_json(args.programs)
    if not isinstance(manifest, dict):
        print("error: cannot read programs manifest", file=sys.stderr)
        return 2
    programs = manifest.get("programs") or []
    if args.only:
        selected = {
            item.strip() for item in args.only.split(",") if item.strip()
        }
        programs = [
            program for program in programs if program["name"] in selected
        ]
    if not programs:
        print("error: no programs selected", file=sys.stderr)
        return 2
    bench_dir = os.path.abspath(
        args.bench_dir
        or manifest.get("default_bench_dir")
        or scale.DEFAULT_BENCH_DIR
    )
    clang = os.path.join(args.build_dir, "bin", "clang")
    tools = {
        "clang": clang,
        "llvm_link": os.path.join(args.build_dir, "bin", "llvm-link"),
        "opt": os.path.join(args.build_dir, "bin", "opt"),
        "llc": os.path.join(args.build_dir, "bin", "llc"),
        "llvm_size": os.path.join(args.build_dir, "bin", "llvm-size"),
    }
    for label, path in tools.items():
        if label == "llvm_size":
            if not os.path.isfile(path):
                tools[label] = None
            continue
        if not os.path.isfile(path) or not os.access(path, os.X_OK):
            print("error: %s not found: %s" % (label, path), file=sys.stderr)
            return 2
    env = os.environ.copy()
    env["LC_ALL"] = "C"
    env["TZ"] = "UTC"
    resource_dir = scale.decode(
        scale.run_command([clang, "-print-resource-dir"], env=env)["stdout"]
    ).strip()
    triple = scale.decode(
        scale.run_command([clang, "-dumpmachine"], env=env)["stdout"]
    ).strip()
    context = {
        "bench_dir": bench_dir,
        **tools,
        "env": env,
        "resource_dir": resource_dir,
        "triple": triple,
    }

    out_dir = os.path.abspath(args.out)
    if os.path.exists(out_dir):
        shutil.rmtree(out_dir)
    scale.ensure_directory(out_dir)
    started = time.perf_counter()
    results = []
    for program in programs:
        workspace = os.path.join(out_dir, program["name"])
        scale.ensure_directory(workspace)
        results.append(build_program(program, args, context, workspace))
    elapsed = time.perf_counter() - started

    document = {
        "schema": "cir-lto-native-lto",
        "schema_version": 1,
        "command": [sys.executable, os.path.abspath(__file__)]
        + list(argv if argv is not None else sys.argv[1:]),
        "config": {
            "triple": triple,
            "resource_dir": resource_dir,
            "repeats": args.repeats,
            "pin_cpu": args.pin_cpu,
            "method": "per-TU bitcode -> llvm-link -> opt -O2 -> "
            "llc -relocation-model=pic -> PIE link",
        },
        "programs": results,
        "wall_seconds": round(elapsed, 4),
    }
    scale.write_json(os.path.join(out_dir, "results.json"), document)

    lines = [
        "# Native LTO baseline",
        "",
        "| Program | native sep median | native LTO median | LTO speedup | "
        "native sep min | native LTO min |",
        "|---|---:|---:|---:|---:|---:|",
    ]
    for result in results:
        rt = result.get("runtime") or {}
        base = rt.get("baseline") or {}
        lto = rt.get("lto") or {}
        lines.append(
            "| %s | %.4f | %.4f | %.4f | %.4f | %.4f |"
            % (
                result["program"],
                base.get("median", 0.0),
                lto.get("median", 0.0),
                rt.get("speedup_median") or 0.0,
                base.get("min", 0.0),
                lto.get("min", 0.0),
            )
        )
    lines.append("")
    report = "\n".join(lines)
    with open(os.path.join(out_dir, "report.md"), "w", encoding="utf-8") as stream:
        stream.write(report)
    sys.stdout.write(report)
    return 0


if __name__ == "__main__":
    sys.exit(main())
