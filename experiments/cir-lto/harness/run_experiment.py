#!/usr/bin/env python3
"""End-to-end harness for the CIR cross-module experiment.

Pipeline per run:

  1. compile every corpus TU with `clang -cc1 -fclangir -emit-cir`;
  2. emit one cir-summary JSON per TU;
  3. emit a bottleneck report per TU in three configurations
     (natural, large-function stress, analysis-limit stress);
  4. build the cross-module index with cir-lto-index;
  5. repeat steps 2 and 4 to measure determinism;
  6. grade the artifacts with harness/grader.py against corpus/manifest.json
     and rubric.json, then write results.json and report.md.

The harness never inspects CIR text: every expectation is checked against the
public JSON schemas, so it also works as an integration test for the tools.
"""

import argparse
import datetime
import hashlib
import json
import os
import shutil
import subprocess
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
EXPERIMENT_ROOT = os.path.dirname(HERE)
REPO_ROOT = os.path.dirname(os.path.dirname(EXPERIMENT_ROOT))

DEFAULT_BUILD_DIR = os.path.join(REPO_ROOT, "build")
DEFAULT_CORPUS = os.path.join(EXPERIMENT_ROOT, "corpus")
DEFAULT_OUT = os.path.join(EXPERIMENT_ROOT, "out", "latest")
DEFAULT_RUBRIC = os.path.join(EXPERIMENT_ROOT, "rubric.json")
DEFAULT_MANIFEST = os.path.join(DEFAULT_CORPUS, "manifest.json")

sys.path.insert(0, HERE)
import grader  # noqa: E402  (import after sys.path setup)


class Runner:
    """Runs external tools and records argv/exit status for results.json."""

    def __init__(self, timeout):
        self.timeout = timeout
        self.records = []

    def run(self, argv):
        started = time.time()
        try:
            process = subprocess.run(
                argv,
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
                text=True,
                timeout=self.timeout,
            )
            result = {
                "returncode": process.returncode,
                "stdout": process.stdout,
                "stderr": process.stderr,
            }
        except subprocess.TimeoutExpired:
            result = {
                "returncode": 124,
                "stdout": "",
                "stderr": "timed out after %ss" % self.timeout,
            }
        except OSError as error:
            result = {
                "returncode": 127,
                "stdout": "",
                "stderr": str(error),
            }
        result["seconds"] = round(time.time() - started, 3)
        result["argv"] = list(argv)
        self.records.append(
            {
                "argv": list(argv),
                "returncode": result["returncode"],
                "seconds": result["seconds"],
            }
        )
        return result


def load_json(path):
    with open(path, "r") as stream:
        return json.load(stream)


def read_json(path):
    try:
        with open(path, "r") as stream:
            return json.load(stream)
    except (OSError, ValueError):
        return None


def file_digest(path):
    digest = hashlib.sha256()
    with open(path, "rb") as stream:
        for chunk in iter(lambda: stream.read(1024 * 1024), b""):
            digest.update(chunk)
    return digest.hexdigest()


def files_equal(first, second):
    try:
        with open(first, "rb") as first_stream, open(second, "rb") as second_stream:
            return first_stream.read() == second_stream.read()
    except OSError:
        return False


def module_label(path):
    base = os.path.basename(path or "")
    for suffix in (".summary.json", ".json", ".cir", ".c"):
        if base.endswith(suffix):
            return base[: -len(suffix)]
    return base


def index_plan_for(index, label):
    for plan in (index or {}).get("plans") or []:
        if module_label(plan.get("module")) == label:
            return plan
    return {}


def stage_result(result):
    return {
        "returncode": result["returncode"],
        "seconds": result.get("seconds", 0.0),
        "stdout_tail": (result.get("stdout") or "")[-2000:],
        "stderr_tail": (result.get("stderr") or "")[-4000:],
    }


def validate_manifest(manifest, corpus_dir):
    problems = []
    if manifest.get("schema") != "cir-experiment-corpus":
        problems.append("manifest schema must be 'cir-experiment-corpus'")
    if manifest.get("version") != 1:
        problems.append("manifest version must be 1")

    modules = manifest.get("modules") or []
    expectations = manifest.get("expectations") or {}
    if len(modules) != expectations.get("modules"):
        problems.append(
            "module count %d != expectations.modules %s"
            % (len(modules), expectations.get("modules"))
        )

    function_module = {}
    for module in modules:
        source = module.get("source")
        if not source:
            problems.append("module without a source")
            continue
        if not os.path.exists(os.path.join(corpus_dir, source)):
            problems.append("source file missing: %s" % source)
        for function in module.get("functions") or []:
            if function in function_module:
                problems.append("duplicate function: %s" % function)
            function_module[function] = source

    if len(function_module) != expectations.get("defined_functions"):
        problems.append(
            "function count %d != expectations.defined_functions %s"
            % (len(function_module), expectations.get("defined_functions"))
        )

    for expected in manifest.get("indirect_calls") or []:
        caller = expected.get("caller")
        source = expected.get("module")
        if caller not in function_module:
            problems.append("indirect caller not in corpus: %s" % caller)
            continue
        if function_module[caller] != source:
            problems.append(
                "indirect caller %s is in %s, manifest says %s"
                % (caller, function_module[caller], source)
            )
        for target in expected.get("targets") or []:
            if target not in function_module:
                problems.append("indirect target not in corpus: %s" % target)

    for direct in manifest.get("direct_calls") or []:
        caller = direct.get("caller")
        if caller not in function_module:
            problems.append("direct caller not in corpus: %s" % caller)

    if not isinstance(manifest.get("inline_threshold"), int):
        problems.append("inline_threshold must be an integer")
    if not manifest.get("bottleneck"):
        problems.append("bottleneck expectations missing")
    return problems


def prepare_out_dir(path, force):
    path = os.path.abspath(path)
    default = os.path.abspath(DEFAULT_OUT)
    if any(character.isspace() for character in path):
        raise SystemExit(
            "error: output path contains whitespace, which MLIR pass option "
            "parsing cannot represent: %s" % path
        )
    if os.path.exists(path):
        if path != default and not force:
            raise SystemExit(
                "error: output directory exists: %s (pass --force to replace it)"
                % path
            )
        shutil.rmtree(path)
    os.makedirs(path)
    return path


def binary_path(explicit, build_dir, name):
    path = explicit or os.path.join(build_dir, "bin", name)
    if not os.path.isfile(path) or not os.access(path, os.X_OK):
        raise SystemExit("error: required binary not found or not executable: %s" % path)
    return path


def run_version(runner, binary):
    result = runner.run([binary, "--version"])
    lines = (result.get("stdout") or "").strip().splitlines()
    return lines[0] if lines else ""


def render_report(results, manifest):
    score = results["score"]
    metrics = results["metrics"]
    expectations = manifest.get("expectations") or {}
    natural = (manifest.get("bottleneck") or {}).get("natural") or {}

    lines = []
    lines.append("# CIR cross-module experiment report")
    lines.append("")
    lines.append("- Generated: %s" % results.get("generated_at"))
    lines.append("- Corpus: %d functions in %d TUs" % (
        expectations.get("defined_functions", 0), len(manifest.get("modules") or [])
    ))
    lines.append("- Inline threshold: %d ops" % results["corpus"]["inline_threshold"])
    lines.append("- Profile: %s" % (results["corpus"].get("profile") or "none"))
    lines.append("- Clang: %s" % results["environment"].get("clang_version", "unknown"))
    lines.append("")
    lines.append("## Score")
    lines.append("")
    lines.append(
        "**%s / %s points (%.2f%%) — grade %s: %s**"
        % (
            score["points"],
            score["max_points"],
            score["percent"],
            score["grade"],
            score["grade_label"],
        )
    )
    if score.get("critical_failure"):
        lines.append("")
        lines.append(
            "> A critical criterion (build or summary schema) failed. The grade "
            "is capped at %.1f%% even though the weighted points are %.2f%%."
            % (score["grade_percent"], score["percent"])
        )
    lines.append("")
    lines.append("| Criterion | Weight | Checks | Score |")
    lines.append("| --- | ---: | ---: | ---: |")
    for criterion in results["criteria"]:
        lines.append(
            "| %s — %s | %g | %d/%d | %.2f |"
            % (
                criterion["id"],
                criterion["title"],
                criterion["weight"],
                criterion["checks_passed"],
                criterion["checks_total"],
                criterion["score"],
            )
        )
    lines.append("")
    lines.append("## Metrics")
    lines.append("")
    expected_rows = [
        ("Modules", expectations.get("modules"), metrics["modules"]),
        ("Defined functions", expectations.get("defined_functions"), metrics["defined_functions"]),
        ("Direct edges", expectations.get("direct_edges"), metrics["direct_edges"]),
        ("Indirect edges", expectations.get("indirect_edges"), metrics["indirect_edges"]),
        ("Summary-resolved indirect", expectations.get("summary_resolved"), metrics["summary_resolved"]),
        ("Summary-unresolved indirect", expectations.get("summary_unresolved"), metrics["summary_unresolved"]),
        ("Index-resolved indirect", expectations.get("index_resolved"), metrics["index_resolved"]),
        ("Index-unresolved indirect", expectations.get("index_unresolved"), metrics["index_unresolved"]),
        ("Exact target sets", expectations.get("index_exact"), metrics["index_exact"]),
        ("Newly resolved by index", expectations.get("newly_resolved"), metrics["newly_resolved"]),
        ("Inline candidates", metrics["expected_inline_candidates"], metrics["inline_candidates"]),
        ("Direct devirtualizations", (expectations.get("apply") or {}).get("transformed_direct"), metrics["apply_direct"]),
        ("Guarded devirtualizations", (expectations.get("apply") or {}).get("transformed_guarded"), metrics["apply_guarded"]),
        ("Skipped indirect calls", (expectations.get("apply") or {}).get("skipped_unresolved"), metrics["apply_skipped"]),
        ("Imported functions", len((manifest.get("import") or {}).get("functions") or []), metrics["imported_functions"]),
        ("Imported globals", len((manifest.get("import") or {}).get("globals") or []), metrics["imported_globals"]),
        ("Materialized declarations", len((manifest.get("import") or {}).get("declarations") or []), metrics["import_declarations"]),
        ("Redirected calls", (manifest.get("import") or {}).get("redirected_calls"), metrics["redirected_calls"]),
        ("Import skipped", (manifest.get("import") or {}).get("skipped"), metrics["import_skipped"]),
        ("Post-summary calls to imports", 0, metrics["post_calls_to_import_candidates"]),
        ("Post-summary imported definitions", 0, metrics["post_imported_definitions"]),
        ("Post-summary renamed globals", len((manifest.get("import") or {}).get("globals") or []), metrics["post_imported_globals"]),
        ("Post-index resolved indirect", (manifest.get("post_apply") or {}).get("index_resolved"), metrics["post_index_resolved"]),
        ("Post-apply direct devirtualizations", (manifest.get("post_apply") or {}).get("transformed"), metrics["post_apply_direct"]),
        ("Final remaining indirect", len((manifest.get("post_apply") or {}).get("remaining_unresolved") or []), metrics["final_remaining_indirect"]),
        ("Final direct call to target", "yes", "yes" if metrics["final_direct_to_target"] else "no"),
        ("ABI compatible", "yes", "yes" if metrics["abi_compatible"] else "no"),
        ("Profile-guided imports", "yes", "yes" if metrics["profile_guided"] else "no"),
        ("Weak definitions", 1 if (manifest.get("linkage") or {}).get("weak_function") else 0, metrics["weak_symbols"]),
        ("Internalization candidates", len((manifest.get("linkage") or {}).get("internalize") or []), metrics["internalize_candidates"]),
        ("Internalized functions", sum(1 for e in (manifest.get("linkage") or {}).get("internalize") or [] if e.get("kind")=="function"), metrics["internalized_functions"]),
        ("Internalized globals", sum(1 for e in (manifest.get("linkage") or {}).get("internalize") or [] if e.get("kind")=="global"), metrics["internalized_globals"]),
        ("Excluded hidden symbols", len((manifest.get("linkage") or {}).get("internalize_excluded") or []), metrics["excluded_hidden"]),
        ("External calls per TU", expectations.get("external_calls_per_tu"), metrics["external_calls_per_tu"]),
        ("Points-to loads", expectations.get("points_to_loads"), metrics["points_to_loads"]),
        ("Points-to unknown", expectations.get("points_to_unknown"), metrics["points_to_unknown"]),
        ("Functions with bottlenecks", natural.get("functions_with_bottlenecks"), metrics["functions_with_bottlenecks"]),
        ("Runtime output match", "yes", "yes" if metrics["execution_match"] else "no"),
        ("Golden checksum match", "yes", "yes" if metrics["golden_match"] else "no"),
        ("Per-TU cache hits", "—", (results.get("cache") or {}).get("hits", 0)),
    ]
    lines.append("| Metric | Expected | Actual |")
    lines.append("| --- | ---: | ---: |")
    for name, expected, actual in expected_rows:
        lines.append("| %s | %s | %s |" % (name, expected, actual))
    lines.append("")
    lines.append(
        "Resolution modes (index): `%s`"
        % json.dumps(metrics["resolution_counts"], sort_keys=True)
    )
    lines.append("")
    lines.append(
        "Direct edge kinds (index): `%s`"
        % json.dumps(metrics["direct_kind_counts"], sort_keys=True)
    )
    lines.append("")

    if results["failures"]:
        lines.append("## Failed checks")
        lines.append("")
        lines.append("| Check | Description | Detail |")
        lines.append("| --- | --- | --- |")
        for failure in results["failures"]:
            detail = (failure.get("detail") or "").replace("|", "\\|")
            detail = detail.replace("\n", " ")
            if len(detail) > 300:
                detail = detail[:297] + "..."
            lines.append(
                "| %s | %s | %s |"
                % (failure["check"], failure["description"], detail)
            )
        lines.append("")
    else:
        lines.append("## Failed checks")
        lines.append("")
        lines.append("None: every rubric check passed.")
        lines.append("")

    lines.append("## Artifacts")
    lines.append("")
    for name in ("out", "index", "results", "report"):
        value = results["artifacts"].get(name)
        if value:
            lines.append("- %s: `%s`" % (name, value))
    lines.append("- summaries: `%s`" % results["artifacts"]["summaries"].get("arith.c", ""))
    lines.append("- bottleneck reports: `%s`" % os.path.dirname(
        (results["artifacts"]["bottlenecks"].get("natural") or {}).get("arith.c", "")
    ))
    lines.append("")
    return "\n".join(lines)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build-dir", default=DEFAULT_BUILD_DIR)
    parser.add_argument("--clang", default=None, help="override the clang binary")
    parser.add_argument("--cir-opt", default=None, help="override the cir-opt binary")
    parser.add_argument("--cir-lto-index", default=None, help="override the cir-lto-index binary")
    parser.add_argument("--corpus", default=DEFAULT_CORPUS)
    parser.add_argument("--manifest", default=DEFAULT_MANIFEST)
    parser.add_argument("--rubric", default=DEFAULT_RUBRIC)
    parser.add_argument("--out", default=DEFAULT_OUT)
    parser.add_argument("--force", action="store_true", help="replace an existing --out directory")
    parser.add_argument("--triple", default=None, help="override the target triple")
    parser.add_argument("--inline-threshold", type=int, default=None)
    parser.add_argument("--inlining-threshold", type=int, default=-1)
    parser.add_argument("--profile", default=None,
                        help="profile JSON with per-function call counts")
    parser.add_argument("--cache-dir", default=os.path.join(EXPERIMENT_ROOT, ".cache"),
                        help="content-addressed cache directory")
    parser.add_argument("--no-cache", action="store_true",
                        help="disable the per-TU artifact cache")
    parser.add_argument("--timeout", type=int, default=300, help="per-command timeout in seconds")
    parser.add_argument("--fail-under", type=float, default=None,
                        help="exit with status 2 if the rubric percent is below this value")
    parser.add_argument("--quiet", action="store_true")
    args = parser.parse_args()

    try:
        manifest = load_json(args.manifest)
        rubric = load_json(args.rubric)
    except (OSError, ValueError) as error:
        raise SystemExit("error: cannot load manifest/rubric: %s" % error)

    problems = validate_manifest(manifest, args.corpus)
    if problems:
        raise SystemExit("error: invalid manifest:\n  " + "\n  ".join(problems))

    triple = args.triple or manifest["triple"]
    threshold = args.inline_threshold
    if threshold is None:
        threshold = int(manifest["inline_threshold"])
    if threshold <= 0:
        raise SystemExit("error: --inline-threshold must be positive")
    if args.inlining_threshold == 0 or args.inlining_threshold < -1:
        raise SystemExit(
            "error: --inlining-threshold must be positive or -1 (unlimited)"
        )
    manifest["inline_threshold"] = threshold

    profile_path = args.profile
    if profile_path is None:
        candidate = os.path.join(EXPERIMENT_ROOT, "corpus", "profile.json")
        if os.path.exists(candidate):
            profile_path = candidate
    profile_args = ["--profile=%s" % profile_path] if profile_path else []

    clang = binary_path(args.clang, args.build_dir, "clang")
    cir_opt = binary_path(args.cir_opt, args.build_dir, "cir-opt")
    cir_lto_index = binary_path(
        args.cir_lto_index, args.build_dir, "cir-lto-index"
    )

    out_dir = prepare_out_dir(args.out, args.force)
    cir_dir = os.path.join(out_dir, "cir")
    summary_dir = os.path.join(out_dir, "summaries")
    repeat_dir = os.path.join(summary_dir, "repeat")
    bottleneck_dir = os.path.join(out_dir, "bottleneck")
    optimized_dir = os.path.join(out_dir, "optimized")
    imported_dir = os.path.join(out_dir, "imported")
    inlined_dir = os.path.join(out_dir, "inlined")
    import_dir = os.path.join(out_dir, "import")
    post_summary_dir = os.path.join(out_dir, "summaries_post")
    postapply_dir = os.path.join(out_dir, "postapply")
    apply_post_dir = os.path.join(out_dir, "apply_post")
    internalized_dir = os.path.join(out_dir, "internalized")
    internalize_dir = os.path.join(out_dir, "internalize")
    final_summary_dir = os.path.join(out_dir, "summaries_final")
    final_dir = os.path.join(out_dir, "final")
    object_dir = os.path.join(out_dir, "objects")
    apply_dir = os.path.join(out_dir, "apply")
    bin_dir = os.path.join(out_dir, "bin")
    for directory in (
        cir_dir,
        summary_dir,
        repeat_dir,
        bottleneck_dir,
        optimized_dir,
        imported_dir,
        inlined_dir,
        import_dir,
        post_summary_dir,
        postapply_dir,
        apply_post_dir,
        internalized_dir,
        internalize_dir,
        final_summary_dir,
        final_dir,
        object_dir,
        apply_dir,
        bin_dir,
    ):
        os.makedirs(directory)

    program_source = (manifest.get("program") or {}).get(
        "source", "program/main.c"
    )
    program_path = os.path.join(EXPERIMENT_ROOT, program_source)
    if not os.path.isfile(program_path):
        raise SystemExit("error: program source not found: %s" % program_path)

    cache_enabled = not args.no_cache
    cache_dir = os.path.abspath(args.cache_dir)
    cache_hits = 0
    cache_misses = 0
    if cache_enabled:
        os.makedirs(cache_dir, exist_ok=True)
    header_digest = hashlib.sha256()
    for name in sorted(os.listdir(args.corpus)):
        if name.endswith(".h"):
            header_digest.update(name.encode("utf-8"))
            header_digest.update(
                file_digest(os.path.join(args.corpus, name)).encode("utf-8")
            )
    header_key = header_digest.hexdigest()

    index_path = os.path.join(out_dir, "index.json")
    index_repeat_path = os.path.join(out_dir, "index.repeat.json")
    results_path = os.path.join(out_dir, "results.json")
    report_path = os.path.join(out_dir, "report.md")

    module_sources = [module["source"] for module in manifest["modules"]]
    large_ops = int(
        manifest["bottleneck"]["large_stress"]["large_function_ops"]
    )
    limited_ops = int(
        manifest["bottleneck"]["analysis_limit_stress"]["max_function_ops"]
    )

    paths = {
        "out": out_dir,
        "cir": {},
        "summaries": {},
        "summaries_repeat": {},
        "bottlenecks": {"natural": {}, "large": {}, "limited": {}},
        "optimized": {},
        "imported": {},
        "inlined": {},
        "final": {},
        "import_stats": {},
        "summaries_post": {},
        "postapply": {},
        "apply_post_stats": {},
        "internalized": {},
        "internalize_stats": {},
        "summaries_final": {},
        "final_clean": {},
        "objects": {},
        "apply_stats": {},
        "index": index_path,
        "index_post": os.path.join(out_dir, "index_post.json"),
        "index_repeat": index_repeat_path,
        "baseline": os.path.join(bin_dir, "baseline"),
        "optimized_binary": os.path.join(bin_dir, "optimized"),
        "program": program_path,
        "results": results_path,
        "report": report_path,
    }
    stages = {
        "compile": {},
        "summary": {},
        "summary_repeat": {},
        "bottleneck_natural": {},
        "bottleneck_large": {},
        "bottleneck_limited": {},
        "index": {},
        "apply": {},
        "verify_optimized": {},
        "import": {},
        "inline": {},
        "summary_post": {},
        "index_post": {},
        "apply_post": {},
        "verify_post": {},
        "internalize": {},
        "optimize_final": {},
        "summary_final": {},
        "emit_obj": {},
        "baseline_build": {},
        "optimized_main": {},
        "optimized_link": {},
        "baseline_run": {},
        "optimized_run": {},
    }
    summaries = {}
    bottlenecks = {"natural": {}, "large": {}, "limited": {}}
    determinism_summaries = {}

    runner = Runner(args.timeout)
    clang_version = run_version(runner, clang)
    started = time.time()

    for module in manifest["modules"]:
        source = module["source"]
        stem = os.path.splitext(source)[0]
        source_path = os.path.join(args.corpus, source)
        cir_path = os.path.join(cir_dir, stem + ".cir")
        summary_path = os.path.join(summary_dir, stem + ".summary.json")
        repeat_path = os.path.join(repeat_dir, stem + ".summary.json")
        natural_path = os.path.join(bottleneck_dir, stem + ".natural.json")
        large_path = os.path.join(bottleneck_dir, stem + ".large.json")
        limited_path = os.path.join(bottleneck_dir, stem + ".limited.json")

        paths["cir"][source] = cir_path
        paths["summaries"][source] = summary_path
        paths["summaries_repeat"][source] = repeat_path
        paths["bottlenecks"]["natural"][source] = natural_path
        paths["bottlenecks"]["large"][source] = large_path
        paths["bottlenecks"]["limited"][source] = limited_path

        cache_entry = None
        cached_files = {}
        if cache_enabled:
            key_material = "|".join(
                [
                    clang_version,
                    str(os.path.getsize(clang)),
                    str(os.path.getmtime(clang)),
                    triple,
                    os.path.abspath(args.corpus),
                    source_path,
                    header_key,
                    file_digest(source_path),
                    "-O2 -fclangir -emit-cir",
                ]
            )
            cache_entry = os.path.join(
                cache_dir,
                hashlib.sha256(key_material.encode("utf-8")).hexdigest(),
            )
            cached_files = {
                "cir": os.path.join(cache_entry, "module.cir"),
                "summary": os.path.join(cache_entry, "summary.json"),
                "natural": os.path.join(cache_entry, "natural.json"),
                "large": os.path.join(cache_entry, "large.json"),
                "limited": os.path.join(cache_entry, "limited.json"),
            }
            cache_valid = all(
                os.path.exists(path) for path in cached_files.values()
            )
            if cache_valid:
                cached_summary = read_json(cached_files["summary"])
                cached_bottlenecks = {
                    mode: read_json(cached_files[mode])
                    for mode in ("natural", "large", "limited")
                }
                cache_valid = cached_summary is not None and all(
                    value is not None for value in cached_bottlenecks.values()
                )
            if cache_valid:
                shutil.copyfile(cached_files["cir"], cir_path)
                shutil.copyfile(cached_files["summary"], summary_path)
                shutil.copyfile(cached_files["summary"], repeat_path)
                for mode, path in (
                    ("natural", natural_path),
                    ("large", large_path),
                    ("limited", limited_path),
                ):
                    shutil.copyfile(cached_files[mode], path)
                cached_stage = {
                    "returncode": 0,
                    "seconds": 0.0,
                    "cached": True,
                    "stdout_tail": "",
                    "stderr_tail": "",
                }
                stages["compile"][source] = cached_stage
                stages["summary"][source] = cached_stage
                stages["summary_repeat"][source] = cached_stage
                stages["bottleneck_natural"][source] = cached_stage
                stages["bottleneck_large"][source] = cached_stage
                stages["bottleneck_limited"][source] = cached_stage
                summaries[source] = cached_summary
                bottlenecks["natural"][source] = cached_bottlenecks["natural"]
                bottlenecks["large"][source] = cached_bottlenecks["large"]
                bottlenecks["limited"][source] = cached_bottlenecks["limited"]
                determinism_summaries[source] = True
                cache_hits += 1
                continue
            cache_misses += 1

        compile_result = runner.run(
            [
                clang,
                "-cc1",
                # -O2 keeps CIRGen from marking every function optnone /
                # no_inline at -O0; source-level inline attributes survive.
                "-O2",
                "-triple",
                triple,
                "-fclangir",
                "-emit-cir",
                "-I",
                args.corpus,
                source_path,
                "-o",
                cir_path,
            ]
        )
        stages["compile"][source] = stage_result(compile_result)
        if compile_result["returncode"] != 0 or not os.path.exists(cir_path):
            summaries[source] = None
            continue

        summary_result = runner.run(
            [
                cir_opt,
                cir_path,
                "--cir-emit-summary=output=%s" % summary_path,
                "-o",
                os.devnull,
            ]
        )
        stages["summary"][source] = stage_result(summary_result)
        summaries[source] = read_json(summary_path)

        repeat_result = runner.run(
            [
                cir_opt,
                cir_path,
                "--cir-emit-summary=output=%s" % repeat_path,
                "-o",
                os.devnull,
            ]
        )
        stages["summary_repeat"][source] = stage_result(repeat_result)
        determinism_summaries[source] = files_equal(summary_path, repeat_path)

        for mode, path, options in (
            ("natural", natural_path, ""),
            ("large", large_path, " large-function-ops=%d" % large_ops),
            ("limited", limited_path, " max-function-ops=%d" % limited_ops),
        ):
            option = "--cir-bottleneck-report=output=%s%s" % (path, options)
            result = runner.run([cir_opt, cir_path, option, "-o", os.devnull])
            key = {
                "natural": "bottleneck_natural",
                "large": "bottleneck_large",
                "limited": "bottleneck_limited",
            }[mode]
            stages[key][source] = stage_result(result)
            bottlenecks[mode][source] = read_json(path)

        if (
            cache_enabled
            and cache_entry
            and os.path.exists(cir_path)
            and os.path.exists(summary_path)
        ):
            os.makedirs(cache_entry, exist_ok=True)
            shutil.copyfile(cir_path, cached_files["cir"])
            shutil.copyfile(summary_path, cached_files["summary"])
            for mode, path in (
                ("natural", natural_path),
                ("large", large_path),
                ("limited", limited_path),
            ):
                if os.path.exists(path):
                    shutil.copyfile(path, cached_files[mode])

    summary_inputs = [
        paths["summaries"][source]
        for source in module_sources
        if os.path.exists(paths["summaries"][source])
    ]
    index_argv = (
        [cir_lto_index, "--inline-threshold=%d" % threshold]
        + profile_args
        + summary_inputs
        + ["-o", index_path]
    )
    index_result = runner.run(index_argv)
    stages["index"]["index"] = stage_result(index_result)
    index = read_json(index_path)

    index_repeat_result = runner.run(
        [cir_lto_index, "--inline-threshold=%d" % threshold]
        + profile_args
        + summary_inputs
        + ["-o", index_repeat_path]
    )
    stages["index"]["index_repeat"] = stage_result(index_repeat_result)
    determinism_index = files_equal(index_path, index_repeat_path)

    apply_stats = {}
    for module in manifest["modules"]:
        source = module["source"]
        stem = os.path.splitext(source)[0]
        cir_path = paths["cir"][source]
        optimized_cir = os.path.join(optimized_dir, stem + ".cir")
        stats_path = os.path.join(apply_dir, stem + ".json")
        object_path = os.path.join(object_dir, stem + ".o")
        paths["optimized"][source] = optimized_cir
        paths["apply_stats"][source] = stats_path
        paths["objects"][source] = object_path

        if not os.path.exists(cir_path):
            stages["apply"][source] = {
                "returncode": 127,
                "stderr_tail": "missing CIR",
            }
            apply_stats[source] = None
            continue

        apply_option = "--cir-apply-index=index=%s module=%s stats=%s" % (
            index_path,
            stem,
            stats_path,
        )
        result = runner.run([cir_opt, cir_path, apply_option, "-o", optimized_cir])
        stages["apply"][source] = stage_result(result)
        apply_stats[source] = read_json(stats_path)
        if result["returncode"] != 0 or not os.path.exists(optimized_cir):
            continue

        verify = runner.run([cir_opt, optimized_cir, "-o", os.devnull])
        stages["verify_optimized"][source] = stage_result(verify)

    # Import and inline functions selected by the index. Modules without an
    # import list keep the apply-index output as their final CIR.
    import_stats = {}
    summaries_post = {}
    for module in manifest["modules"]:
        source = module["source"]
        stem = os.path.splitext(source)[0]
        applied_cir = paths["optimized"][source]
        imported_cir = os.path.join(imported_dir, stem + ".cir")
        inlined_cir = os.path.join(inlined_dir, stem + ".cir")
        import_stats_path = os.path.join(import_dir, stem + ".json")
        post_summary_path = os.path.join(
            post_summary_dir, stem + ".summary.json"
        )
        paths["imported"][source] = imported_cir
        paths["inlined"][source] = inlined_cir
        paths["import_stats"][source] = import_stats_path
        paths["summaries_post"][source] = post_summary_path

        final_cir = applied_cir
        plan = index_plan_for(index, stem)
        import_candidates = plan.get("import_candidates") or []
        if import_candidates and os.path.exists(applied_cir):
            import_option = (
                "--cir-import-index=index=%s module=%s cir-dir=%s stats=%s"
                % (index_path, stem, cir_dir, import_stats_path)
            )
            result = runner.run(
                [cir_opt, applied_cir, import_option, "-o", imported_cir]
            )
            stages["import"][source] = stage_result(result)
            import_stats[source] = read_json(import_stats_path)
            if result["returncode"] == 0 and os.path.exists(imported_cir):
                inline_result = runner.run(
                    [
                        cir_opt,
                        imported_cir,
                        # The generic MLIR inliner only rewrites terminators
                        # of top-level blocks. Early returns in nested
                        # cir.scope/cir.if regions must be flattened first.
                        "--cir-flatten-cfg",
                        "--cir-goto-solver",
                    ]
                    + (
                        ["--inline"]
                        if args.inlining_threshold < 0
                        else [
                            "--inline=inlining-threshold=%d"
                            % args.inlining_threshold
                        ]
                    )
                    + [
                        "--symbol-dce",
                        "-o",
                        inlined_cir,
                    ]
                )
                stages["inline"][source] = stage_result(inline_result)
                if (
                    inline_result["returncode"] == 0
                    and os.path.exists(inlined_cir)
                ):
                    final_cir = inlined_cir
        else:
            import_stats[source] = None

        paths["final"][source] = final_cir
        if os.path.exists(final_cir):
            post_result = runner.run(
                [
                    cir_opt,
                    final_cir,
                    "--cir-emit-summary=output=%s" % post_summary_path,
                    "-o",
                    os.devnull,
                ]
            )
            stages["summary_post"][source] = stage_result(post_result)
            summaries_post[source] = read_json(post_summary_path)
        else:
            summaries_post[source] = None

    # Iterative step: post-inline summaries can expose new exact indirect
    # calls (inlining substitutes function-pointer arguments). Re-index, apply
    # the new plan, then run the final CIR cleanup.
    post_summary_inputs = [
        paths["summaries_post"][source]
        for source in module_sources
        if os.path.exists(paths["summaries_post"].get(source, ""))
    ]
    index_post_path = paths["index_post"]
    index_post_result = runner.run(
        [cir_lto_index, "--inline-threshold=%d" % threshold]
        + profile_args
        + post_summary_inputs
        + ["-o", index_post_path]
    )
    stages["index_post"]["index_post"] = stage_result(index_post_result)
    index_post = read_json(index_post_path)

    apply_post_stats = {}
    internalize_stats = {}
    summaries_final = {}
    for module in manifest["modules"]:
        source = module["source"]
        stem = os.path.splitext(source)[0]
        current_cir = paths["final"][source]
        postapply_cir = os.path.join(postapply_dir, stem + ".cir")
        stats_path = os.path.join(apply_post_dir, stem + ".json")
        internalized_cir = os.path.join(internalized_dir, stem + ".cir")
        internalize_stats_path = os.path.join(internalize_dir, stem + ".json")
        final_cir = os.path.join(final_dir, stem + ".cir")
        final_summary_path = os.path.join(
            final_summary_dir, stem + ".summary.json"
        )
        paths["postapply"][source] = postapply_cir
        paths["apply_post_stats"][source] = stats_path
        paths["internalized"][source] = internalized_cir
        paths["internalize_stats"][source] = internalize_stats_path
        paths["final_clean"][source] = final_cir
        paths["summaries_final"][source] = final_summary_path

        if not os.path.exists(current_cir):
            apply_post_stats[source] = None
            summaries_final[source] = None
            continue

        option = "--cir-apply-index=index=%s module=%s stats=%s" % (
            index_post_path,
            stem,
            stats_path,
        )
        result = runner.run([cir_opt, current_cir, option, "-o", postapply_cir])
        stages["apply_post"][source] = stage_result(result)
        apply_post_stats[source] = read_json(stats_path)
        postapply = current_cir
        if result["returncode"] == 0 and os.path.exists(postapply_cir):
            verify = runner.run([cir_opt, postapply_cir, "-o", os.devnull])
            stages["verify_post"][source] = stage_result(verify)
            if verify["returncode"] == 0:
                postapply = postapply_cir

        internally = postapply
        if os.path.exists(postapply):
            internalize_option = (
                "--cir-internalize-index=index=%s module=%s stats=%s"
                % (index_post_path, stem, internalize_stats_path)
            )
            result = runner.run(
                [
                    cir_opt,
                    postapply,
                    internalize_option,
                    "-o",
                    internalized_cir,
                ]
            )
            stages["internalize"][source] = stage_result(result)
            internalize_stats[source] = read_json(internalize_stats_path)
            if result["returncode"] == 0 and os.path.exists(internalized_cir):
                internally = internalized_cir

        cleaned = internally
        if os.path.exists(internally):
            cleanup = runner.run(
                [
                    cir_opt,
                    internally,
                    "--cir-simplify",
                    "--cir-canonicalize",
                    "--cir-hoist-allocas",
                    "-o",
                    final_cir,
                ]
            )
            stages["optimize_final"][source] = stage_result(cleanup)
            if cleanup["returncode"] == 0 and os.path.exists(final_cir):
                cleaned = final_cir
        paths["final"][source] = cleaned

        if os.path.exists(cleaned):
            final_summary = runner.run(
                [
                    cir_opt,
                    cleaned,
                    "--cir-emit-summary=output=%s" % final_summary_path,
                    "-o",
                    os.devnull,
                ]
            )
            stages["summary_final"][source] = stage_result(final_summary)
            summaries_final[source] = read_json(final_summary_path)
        else:
            summaries_final[source] = None

    for module in manifest["modules"]:
        source = module["source"]
        final_cir = paths["final"].get(source, "")
        object_path = paths["objects"].get(source)
        if not object_path or not os.path.exists(final_cir):
            stages["emit_obj"][source] = {
                "returncode": 127,
                "stderr_tail": "missing final CIR",
            }
            continue
        emit = runner.run(
            [
                clang,
                "-cc1",
                "-triple",
                triple,
                "-fclangir",
                "-emit-obj",
                final_cir,
                "-o",
                object_path,
            ]
        )
        stages["emit_obj"][source] = stage_result(emit)

    baseline_sources = [
        os.path.join(args.corpus, module["source"])
        for module in manifest["modules"]
    ]
    baseline_path = paths["baseline"]
    baseline_build = runner.run(
        [clang, "-I", args.corpus]
        + baseline_sources
        + [program_path, "-o", baseline_path]
    )
    stages["baseline_build"]["baseline"] = stage_result(baseline_build)

    main_object = os.path.join(object_dir, "main.o")
    main_result = runner.run(
        [clang, "-c", "-I", args.corpus, program_path, "-o", main_object]
    )
    stages["optimized_main"]["main"] = stage_result(main_result)

    object_files = [
        paths["objects"][module["source"]]
        for module in manifest["modules"]
        if os.path.exists(paths["objects"][module["source"]])
    ]
    optimized_binary = paths["optimized_binary"]
    link_result = runner.run(
        [clang] + object_files + [main_object, "-o", optimized_binary]
    )
    stages["optimized_link"]["optimized"] = stage_result(link_result)

    def run_executable(path):
        if not os.path.exists(path):
            return {
                "returncode": 127,
                "stdout": "",
                "stderr": "executable not found: %s" % path,
            }
        return runner.run([path])

    baseline_run = run_executable(baseline_path)
    optimized_run = run_executable(optimized_binary)
    stages["baseline_run"]["baseline"] = stage_result(baseline_run)
    stages["optimized_run"]["optimized"] = stage_result(optimized_run)

    expected_stdout = (manifest.get("program") or {}).get("expected_stdout", "")
    execution = {
        "baseline": {
            "returncode": baseline_run["returncode"],
            "stdout": baseline_run.get("stdout", ""),
            "stderr": (baseline_run.get("stderr") or "")[-2000:],
        },
        "optimized": {
            "returncode": optimized_run["returncode"],
            "stdout": optimized_run.get("stdout", ""),
            "stderr": (optimized_run.get("stderr") or "")[-2000:],
        },
        "expected_stdout": expected_stdout,
        "match": (
            baseline_run["returncode"] == optimized_run["returncode"]
            and baseline_run.get("stdout", "")
            == optimized_run.get("stdout", "")
        ),
        "golden_match": (
            baseline_run["returncode"] == 0
            and baseline_run.get("stdout", "").strip()
            == expected_stdout.strip()
        ),
    }

    artifacts = {
        "summaries": summaries,
        "bottlenecks": bottlenecks,
        "index": index,
        "apply_stats": apply_stats,
        "import_stats": import_stats,
        "summaries_post": summaries_post,
        "index_post": index_post,
        "apply_post_stats": apply_post_stats,
        "internalize_stats": internalize_stats,
        "summaries_final": summaries_final,
        "execution": execution,
        "cache": {
            "enabled": cache_enabled,
            "hits": cache_hits,
            "misses": cache_misses,
        },
        "paths": paths,
        "stages": stages,
        "determinism": {
            "summaries": determinism_summaries,
            "index": determinism_index,
        },
    }

    results = grader.grade(manifest, rubric, artifacts)
    results["generated_at"] = (
        datetime.datetime.utcnow().replace(microsecond=0).isoformat() + "Z"
    )
    results["corpus"] = {
        "path": os.path.abspath(args.corpus),
        "manifest": os.path.abspath(args.manifest),
        "rubric": os.path.abspath(args.rubric),
        "triple": triple,
        "inline_threshold": threshold,
        "inlining_threshold": args.inlining_threshold,
        "profile": os.path.abspath(profile_path) if profile_path else None,
    }
    results["environment"] = {
        "repo_root": REPO_ROOT,
        "build_dir": os.path.abspath(args.build_dir),
        "clang": clang,
        "clang_version": clang_version,
        "python": sys.version.split()[0],
        "elapsed_seconds": round(time.time() - started, 3),
    }
    results["cache"] = {
        "enabled": cache_enabled,
        "dir": cache_dir,
        "hits": cache_hits,
        "misses": cache_misses,
    }
    results["artifacts"] = paths
    results["execution"] = execution
    results["commands"] = runner.records

    with open(results_path, "w") as stream:
        json.dump(results, stream, indent=2, sort_keys=False)
        stream.write("\n")
    with open(report_path, "w") as stream:
        stream.write(render_report(results, manifest))
        stream.write("\n")

    score = results["score"]
    if not args.quiet:
        print(
            "CIR experiment: %s/%s points (%.2f%%) — grade %s (%s)"
            % (
                score["points"],
                score["max_points"],
                score["percent"],
                score["grade"],
                score["grade_label"],
            )
        )
        for criterion in results["criteria"]:
            print(
                "  %s %-5s %5.2f/%-5g checks %d/%d"
                % (
                    criterion["id"],
                    "PASS" if criterion["checks_passed"] == criterion["checks_total"] else "FAIL",
                    criterion["score"],
                    criterion["weight"],
                    criterion["checks_passed"],
                    criterion["checks_total"],
                )
            )
        if score.get("critical_failure"):
            print(
                "  critical criterion failed: grade capped at %.1f%%"
                % score["grade_percent"]
            )
        if results["failures"]:
            print("  %d failed check(s); see %s" % (len(results["failures"]), report_path))
        print("  report: %s" % report_path)
        print("  results: %s" % results_path)

    if args.fail_under is not None and score["percent"] < args.fail_under:
        return 2
    return 0


if __name__ == "__main__":
    sys.exit(main())
