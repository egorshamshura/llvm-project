"""Rubric grader for the CIR cross-module experiment.

The harness in run_experiment.py produces artifacts (CIR files, per-TU JSON
summaries, bottleneck reports and the cross-module index).  This module turns
those artifacts plus corpus/manifest.json into a list of concrete checks,
scores them against rubric.json, and returns a machine-readable result.

Everything here is deliberately read-only and deterministic: running the
grader twice on the same artifacts yields the same score.
"""

import os


def label(path):
    """Map a source, CIR, summary or index module path to a stable label.

    Examples: ``arith.c`` and ``.../arith.summary.json`` both become
    ``arith``.  This lets the manifest refer to source files while the index
    reports the paths of summary inputs.
    """
    if not path:
        return ""
    base = os.path.basename(path)
    for suffix in (".summary.json", ".json", ".cir", ".c"):
        if base.endswith(suffix):
            return base[: -len(suffix)]
    return base


class Grader:
    def __init__(self, manifest, rubric, artifacts):
        self.manifest = manifest
        self.rubric = rubric
        self.artifacts = artifacts or {}

        self.summaries = self.artifacts.get("summaries") or {}
        self.bottlenecks = self.artifacts.get("bottlenecks") or {}
        self.index = self.artifacts.get("index") or {}
        self.paths = self.artifacts.get("paths") or {}
        self.stages = self.artifacts.get("stages") or {}
        self.determinism = self.artifacts.get("determinism") or {}

        self.module_sources = [m["source"] for m in manifest.get("modules", [])]
        self.function_module = {}
        for module in manifest.get("modules", []):
            for function in module.get("functions", []):
                self.function_module[function] = module["source"]
        self.expected_functions = set(self.function_module)
        self.threshold = int(manifest.get("inline_threshold", 40))

        self.checks = {}

    # ------------------------------------------------------------------
    # Check collection helpers
    # ------------------------------------------------------------------

    def add(self, criterion, description, passed, detail=""):
        checks = self.checks.setdefault(criterion, [])
        checks.append(
            {
                "id": "%s.%d" % (criterion, len(checks) + 1),
                "description": description,
                "passed": bool(passed),
                "detail": detail,
            }
        )

    def module_summary(self, source):
        return self.summaries.get(source) or {}

    def summary_function(self, source, name):
        for function in self.module_summary(source).get("functions", []):
            if function.get("name") == name:
                return function
        return None

    def summary_indirect_edges(self, source):
        call_graph = self.module_summary(source).get("call_graph") or {}
        return call_graph.get("indirect") or []

    def summary_indirect_edge(self, source, caller):
        for edge in self.summary_indirect_edges(source):
            if edge.get("caller") == caller:
                return edge
        return None

    def index_indirect_edges(self):
        call_graph = self.index.get("call_graph") or {}
        return call_graph.get("indirect") or []

    def index_indirect_edge(self, caller):
        for edge in self.index_indirect_edges():
            if edge.get("caller") == caller:
                return edge
        return None

    def index_direct_edges(self):
        call_graph = self.index.get("call_graph") or {}
        return call_graph.get("direct") or []

    def index_direct_edge(self, caller, callee):
        for edge in self.index_direct_edges():
            if edge.get("caller") == caller and edge.get("callee") == callee:
                return edge
        return None

    def index_symbols(self):
        symbols = (self.index.get("symbols") or {}).get("external_functions") or []
        return {symbol.get("name"): symbol for symbol in symbols}

    def index_plans(self):
        return self.index.get("plans") or []

    def plan_for_module(self, source):
        wanted = label(source)
        for plan in self.index_plans():
            if label(plan.get("module")) == wanted:
                return plan
        return {}

    # ------------------------------------------------------------------
    # Criteria
    # ------------------------------------------------------------------

    def check_c1(self):
        modules = self.module_sources
        stages = self.stages

        compiled = stages.get("compile") or {}
        cir_paths = self.paths.get("cir") or {}
        ok = len(compiled) == len(modules)
        problems = []
        for source in modules:
            result = compiled.get(source) or {}
            if result.get("returncode") != 0:
                problems.append("%s: clang exited %s" % (source, result.get("returncode")))
            elif not os.path.exists(cir_paths.get(source, "")):
                problems.append("%s: CIR file missing" % source)
        self.add(
            "C1",
            "All %d translation units compile to CIR" % len(modules),
            ok and not problems,
            "; ".join(problems),
        )

        summaries = stages.get("summary") or {}
        problems = []
        for source in modules:
            result = summaries.get(source) or {}
            if result.get("returncode") != 0:
                problems.append("%s: cir-opt exited %s" % (source, result.get("returncode")))
            elif not self.summaries.get(source):
                problems.append("%s: summary not parsed" % source)
        self.add(
            "C1",
            "All per-TU summaries are emitted and parse as JSON",
            len(summaries) == len(modules) and not problems,
            "; ".join(problems),
        )

        natural = stages.get("bottleneck_natural") or {}
        problems = []
        for source in modules:
            result = natural.get(source) or {}
            if result.get("returncode") != 0:
                problems.append("%s: cir-opt exited %s" % (source, result.get("returncode")))
            elif not (self.bottlenecks.get("natural") or {}).get(source):
                problems.append("%s: report not parsed" % source)
        self.add(
            "C1",
            "All natural bottleneck reports are emitted and parse as JSON",
            len(natural) == len(modules) and not problems,
            "; ".join(problems),
        )

        index_result = (stages.get("index") or {}).get("index") or {}
        self.add(
            "C1",
            "cir-lto-index runs successfully and produces a JSON index",
            index_result.get("returncode") == 0 and bool(self.index),
            "returncode=%s, index_parsed=%s"
            % (index_result.get("returncode"), bool(self.index)),
        )

        defined = set()
        for source in modules:
            for function in self.module_summary(source).get("functions", []):
                if not function.get("is_declaration"):
                    defined.add(function.get("name"))
        self.add(
            "C1",
            "The corpus exposes exactly %d defined functions"
            % int(self.manifest["expectations"]["defined_functions"]),
            defined == self.expected_functions,
            "defined=%d, missing=%s, unexpected=%s"
            % (
                len(defined),
                sorted(self.expected_functions - defined)[:8],
                sorted(defined - self.expected_functions)[:8],
            ),
        )

    def check_c2(self):
        modules = self.module_sources
        triple = self.manifest.get("triple")

        problems = []
        for source in modules:
            summary = self.summaries.get(source)
            if not summary:
                problems.append("%s: missing" % source)
                continue
            if summary.get("schema") != "cir-summary":
                problems.append("%s: bad schema" % source)
            if summary.get("schema_version") != 1:
                problems.append("%s: bad schema_version" % source)
            if summary.get("producer") != "cir-emit-summary":
                problems.append("%s: bad producer" % source)
            if not summary.get("module"):
                problems.append("%s: empty module name" % source)
            if triple and summary.get("triple") != triple:
                problems.append("%s: triple %r" % (source, summary.get("triple")))
        self.add(
            "C2",
            "Every summary carries the cir-summary v1 schema, producer and triple",
            not problems,
            "; ".join(problems),
        )

        problems = []
        for module in self.manifest.get("modules", []):
            source = module["source"]
            for name in module["functions"]:
                function = self.summary_function(source, name)
                if function is None:
                    problems.append("%s: %s missing" % (source, name))
                    continue
                if function.get("is_declaration"):
                    problems.append("%s: %s marked as declaration" % (source, name))
                    continue
                signature = function.get("signature") or {}
                if not isinstance(signature.get("inputs"), list) or not isinstance(
                    signature.get("returns"), list
                ):
                    problems.append("%s: %s has no signature lists" % (source, name))
        self.add(
            "C2",
            "All manifest functions are definitions with typed signatures",
            not problems,
            "; ".join(problems[:12]),
        )

        problems = []
        total_direct = 0
        total_indirect = 0
        for source in modules:
            summary = self.module_summary(source)
            functions = summary.get("functions") or []
            call_graph = summary.get("call_graph") or {}
            direct = call_graph.get("direct") or []
            indirect = call_graph.get("indirect") or []
            stat_direct = sum(f.get("direct_calls", 0) for f in functions)
            stat_indirect = sum(f.get("indirect_calls", 0) for f in functions)
            if stat_direct != len(direct):
                problems.append(
                    "%s: direct stats %d != edges %d"
                    % (source, stat_direct, len(direct))
                )
            if stat_indirect != len(indirect):
                problems.append(
                    "%s: indirect stats %d != edges %d"
                    % (source, stat_indirect, len(indirect))
                )
            total_direct += len(direct)
            total_indirect += len(indirect)
        expectations = self.manifest["expectations"]
        if total_direct != expectations["direct_edges"]:
            problems.append("total direct %d != expected %d" % (total_direct, expectations["direct_edges"]))
        if total_indirect != expectations["indirect_edges"]:
            problems.append(
                "total indirect %d != expected %d"
                % (total_indirect, expectations["indirect_edges"])
            )
        self.add(
            "C2",
            "Call-graph edges agree with per-function statistics and corpus totals",
            not problems,
            "; ".join(problems),
        )

        problems = []
        tables_global = None
        for global_ in self.module_summary("tables.c").get("globals", []):
            if global_.get("name") == "exported_table":
                tables_global = global_
        if not tables_global:
            problems.append("tables.c: exported_table missing")
        else:
            if set(tables_global.get("function_targets") or []) != {"add", "sub"}:
                problems.append(
                    "tables.c: exported_table targets %r"
                    % (tables_global.get("function_targets"),)
                )
            if not tables_global.get("has_initializer"):
                problems.append("tables.c: exported_table has no initializer")
        app_global = None
        for global_ in self.module_summary("app.c").get("globals", []):
            if global_.get("name") == "exported_table":
                app_global = global_
        if not app_global:
            problems.append("app.c: exported_table declaration missing")
        else:
            if app_global.get("has_initializer"):
                problems.append("app.c: exported_table unexpectedly has an initializer")
            if app_global.get("function_targets"):
                problems.append(
                    "app.c: exported_table names targets it cannot know: %r"
                    % (app_global.get("function_targets"),)
                )
        self.add(
            "C2",
            "Exported table targets are known in the defining TU only",
            not problems,
            "; ".join(problems),
        )

        problems = []
        for source in modules:
            types = self.module_summary(source).get("types") or []
            if not types:
                problems.append("%s: empty type table" % source)
        table_type = None
        for type_ in self.module_summary("tables.c").get("types", []):
            if type_.get("kind") == "struct" and type_.get("name") == "dispatch_table":
                table_type = type_
        if not table_type:
            problems.append("tables.c: struct dispatch_table missing from type table")
        else:
            if not table_type.get("members"):
                problems.append("tables.c: dispatch_table has no members")
            layout = table_type.get("layout")
            if not isinstance(layout, dict) or not layout:
                problems.append("tables.c: dispatch_table has no layout")
        self.add(
            "C2",
            "The type table includes the record layout consumed by struct dispatch",
            not problems,
            "; ".join(problems),
        )

    def check_c3(self):
        for expected in self.manifest.get("indirect_calls", []):
            if not expected.get("summary_resolved"):
                continue
            source = expected["module"]
            caller = expected["caller"]
            wanted = set(expected.get("targets") or [])
            edge = self.summary_indirect_edge(source, caller)
            actual = sorted(edge.get("targets") or []) if edge else []
            passed = (
                edge is not None
                and edge.get("resolved") is True
                and set(actual) == wanted
            )
            self.add(
                "C3",
                "%s: summary resolves %s to %s"
                % (source, caller, sorted(wanted)),
                passed,
                "got resolved=%s targets=%s"
                % (edge.get("resolved") if edge else None, actual),
            )

    def check_c4(self):
        for expected in self.manifest.get("indirect_calls", []):
            resolution = expected.get("index_resolution")
            if resolution == "unresolved":
                continue
            caller = expected["caller"]
            wanted_targets = set(expected.get("targets") or [])
            wanted_pairs = {
                (label(self.function_module[target]), target) for target in wanted_targets
            }
            edge = self.index_indirect_edge(caller)
            actual_pairs = set()
            actual_resolution = None
            actual_newly = None
            if edge:
                actual_resolution = edge.get("resolution")
                actual_newly = bool(edge.get("newly_resolved"))
                actual_pairs = {
                    (label(target.get("module")), target.get("name"))
                    for target in edge.get("targets") or []
                }
            actual_exact = bool(edge.get("targets_exact")) if edge else None
            wanted_exact = bool(expected.get("targets_exact", True))
            passed = (
                edge is not None
                and edge.get("resolved") is True
                and actual_resolution == resolution
                and actual_pairs == wanted_pairs
                and actual_newly == bool(expected.get("newly_resolved"))
                and actual_exact == wanted_exact
            )
            self.add(
                "C4",
                "%s: index resolution %s -> %s (exact=%s)"
                % (caller, resolution, sorted(wanted_pairs), wanted_exact),
                passed,
                "got resolved=%s resolution=%s newly=%s exact=%s targets=%s"
                % (
                    edge.get("resolved") if edge else None,
                    actual_resolution,
                    actual_newly,
                    actual_exact,
                    sorted(actual_pairs),
                ),
            )

    def expected_inline_candidates(self):
        symbols = self.index_symbols()
        expected = set()
        for direct in self.manifest.get("direct_calls", []):
            caller = direct["caller"]
            callee = direct["callee"]
            caller_module = self.function_module[caller]
            callee_module = self.function_module.get(callee)
            if callee_module is None or callee_module == caller_module:
                continue
            symbol = symbols.get(callee)
            if (
                symbol is not None
                and not symbol.get("uses_local_state")
                and not symbol.get("uses_tls")
                and not symbol.get("uses_guarded_static")
                and not symbol.get("uses_eh")
                and not symbol.get("uses_varargs")
                and not symbol.get("no_inline")
                and symbol.get("ops", 0) <= self.threshold
            ):
                expected.add((label(caller_module), callee))
        return expected

    def check_c5(self):
        for expected in self.manifest.get("direct_calls", []):
            caller = expected["caller"]
            callee = expected["callee"]
            caller_module = self.function_module[caller]
            callee_module = self.function_module.get(callee)
            if callee_module is None:
                wanted_kind = "external_unresolved"
            elif callee_module == caller_module:
                wanted_kind = "intra_module"
            else:
                wanted_kind = "cross_module_defined"
            edge = self.index_direct_edge(caller, callee)
            passed = edge is not None and edge.get("kind") == wanted_kind
            detail = "got kind=%s" % (edge.get("kind") if edge else None)
            if passed and wanted_kind == "cross_module_defined":
                wanted_module = label(callee_module)
                actual_module = label(edge.get("callee_module"))
                passed = actual_module == wanted_module
                detail = "got callee_module=%s, want %s" % (
                    actual_module,
                    wanted_module,
                )
            self.add(
                "C5",
                "%s -> %s is %s" % (caller, callee, wanted_kind),
                passed,
                detail,
            )

        expected_inline = self.expected_inline_candidates()

        actual_inline = set()
        for plan in self.index_plans():
            caller_module = label(plan.get("module"))
            for candidate in plan.get("inline_candidates") or []:
                actual_inline.add((caller_module, candidate.get("callee")))
        self.add(
            "C5",
            "Inline candidates are exactly the small, clone-safe cross-module callees",
            expected_inline == actual_inline,
            "missing=%s, unexpected=%s"
            % (
                sorted(expected_inline - actual_inline),
                sorted(actual_inline - expected_inline),
            ),
        )

        expected_external = {
            direct["callee"]
            for direct in self.manifest.get("direct_calls", [])
            if direct["callee"] not in self.function_module
        }
        actual_external = set()
        for plan in self.index_plans():
            for edge in plan.get("unresolved_external_calls") or []:
                actual_external.add(edge.get("callee"))
        self.add(
            "C5",
            "Calls to symbols with no definition are reported as unresolved externals",
            expected_external == actual_external,
            "missing=%s, unexpected=%s"
            % (
                sorted(expected_external - actual_external),
                sorted(actual_external - expected_external),
            ),
        )

    def check_c6(self):
        for expected in self.manifest.get("indirect_calls", []):
            if expected.get("index_resolution") != "unresolved":
                continue
            source = expected["module"]
            caller = expected["caller"]

            summary_edge = self.summary_indirect_edge(source, caller)
            summary_ok = summary_edge is None or (
                summary_edge.get("resolved") is False
                and not (summary_edge.get("targets") or [])
                and summary_edge.get("targets_exact") is False
            )

            index_edge = self.index_indirect_edge(caller)
            index_ok = (
                index_edge is not None
                and index_edge.get("resolved") is False
                and not (index_edge.get("targets") or [])
                and index_edge.get("targets_exact") is False
            )
            self.add(
                "C6",
                "%s stays unresolved in the summary and the index" % caller,
                summary_ok and index_ok,
                "summary=%s, index=%s"
                % (
                    "unresolved"
                    if summary_ok
                    else "resolved=%s targets=%s"
                    % (
                        summary_edge.get("resolved") if summary_edge else None,
                        (summary_edge or {}).get("targets"),
                    ),
                    "unresolved"
                    if index_ok
                    else "resolved=%s targets=%s"
                    % (
                        (index_edge or {}).get("resolved"),
                        (index_edge or {}).get("targets"),
                    ),
                ),
            )

        ambiguous = []
        symbols_section = self.index.get("symbols") or {}
        for group in ("external_functions", "external_globals"):
            for symbol in symbols_section.get(group) or []:
                if symbol.get("multiple_definitions"):
                    ambiguous.append(symbol.get("name"))
        self.add(
            "C6",
            "No symbol has multiple definitions in the index",
            not ambiguous,
            "ambiguous=%s" % sorted(ambiguous),
        )

        symbols = self.index_symbols()
        bad = []
        for edge in self.index_indirect_edges():
            if not edge.get("resolved"):
                continue
            for target in edge.get("targets") or []:
                name = target.get("name")
                symbol = symbols.get(name)
                definitions = (symbol or {}).get("definitions") or []
                if len(definitions) != 1:
                    bad.append("%s (%d definitions)" % (name, len(definitions)))
        self.add(
            "C6",
            "Every resolved indirect target has exactly one definition",
            not bad,
            "bad targets=%s" % sorted(set(bad))[:12],
        )

    def check_c7(self):
        natural = self.bottlenecks.get("natural") or {}
        natural_expected = self.manifest.get("bottleneck", {}).get("natural", {})
        large_ops = int(natural_expected.get("large_function_ops", 1000))
        max_ops = int(natural_expected.get("max_function_ops", 5000))

        problems = []
        totals = {
            "defined_functions": 0,
            "functions_with_bottlenecks": 0,
            "analysis_limited_functions": 0,
            "indirect_calls": 0,
            "unresolved_indirect_calls": 0,
            "external_calls": 0,
            "points_to_loads": 0,
            "points_to_unknown": 0,
            "points_to_concrete": 0,
        }
        for source in self.module_sources:
            report = natural.get(source)
            if not report:
                problems.append("%s: missing report" % source)
                continue
            summary = report.get("summary") or {}
            functions = report.get("functions") or []
            if summary.get("defined_functions") != len(functions):
                problems.append("%s: defined_functions != functions length" % source)
            flagged = sum(1 for f in functions if f.get("bottlenecks"))
            if summary.get("functions_with_bottlenecks") != flagged:
                problems.append("%s: functions_with_bottlenecks mismatch" % source)
            limited = sum(1 for f in functions if f.get("analysis_limit"))
            if summary.get("analysis_limited_functions") != limited:
                problems.append("%s: analysis_limited_functions mismatch" % source)
            for key in (
                "indirect_calls",
                "unresolved_indirect_calls",
                "external_calls",
                "points_to_loads",
                "points_to_unknown",
                "points_to_concrete",
            ):
                actual = sum(f.get(key, 0) for f in functions)
                if summary.get(key) != actual:
                    problems.append("%s: %s aggregate mismatch" % (source, key))
                totals[key] += summary.get(key, 0)
            totals["defined_functions"] += summary.get("defined_functions", 0)
            totals["functions_with_bottlenecks"] += summary.get(
                "functions_with_bottlenecks", 0
            )
            totals["analysis_limited_functions"] += summary.get(
                "analysis_limited_functions", 0
            )
            if summary.get("points_to_loads", 0) != summary.get(
                "points_to_unknown", 0
            ) + summary.get("points_to_concrete", 0):
                problems.append("%s: points-to buckets do not sum to loads" % source)
        for key, wanted in natural_expected.items():
            if key in ("large_function_ops", "max_function_ops"):
                continue
            if totals.get(key) != wanted:
                problems.append(
                    "total %s=%s, expected %s" % (key, totals.get(key), wanted)
                )
        self.add(
            "C7",
            "Natural bottleneck aggregates are internally consistent and match the corpus",
            not problems,
            "; ".join(problems[:12]),
        )

        problems = []
        for source in self.module_sources:
            report = (natural.get(source) or {}).get("functions") or []
            by_name = {f.get("name"): f for f in report}
            for name in self.function_module:
                if self.function_module[name] != source:
                    continue
                stats = self.summary_function(source, name)
                function = by_name.get(name)
                if stats is None or function is None:
                    problems.append("%s: missing stats/report" % name)
                    continue
                flags = set(function.get("bottlenecks") or [])
                expected_flags = set()
                if stats.get("unresolved_indirect_calls", 0) > 0:
                    expected_flags.add("unresolved_indirect_call")
                if stats.get("external_calls", 0) > 0:
                    expected_flags.add("external_calls")
                if stats.get("ops", 0) > max_ops:
                    expected_flags.add("analysis_limit")
                if stats.get("ops", 0) >= large_ops:
                    expected_flags.add("large_function")
                loads = function.get("points_to_loads", 0)
                unknown = function.get("points_to_unknown", 0)
                if loads > 0 and unknown * 2 >= loads:
                    expected_flags.add("points_to_unknown")
                if flags != expected_flags:
                    problems.append(
                        "%s: flags %s != expected %s"
                        % (name, sorted(flags), sorted(expected_flags))
                    )
        self.add(
            "C7",
            "Per-function bottleneck flags follow the summary facts and thresholds",
            not problems,
            "; ".join(problems[:12]),
        )

        stress_expected = self.manifest.get("bottleneck", {}).get("large_stress", {})
        large = self.bottlenecks.get("large") or {}
        problems = []
        total_flagged = 0
        for source in self.module_sources:
            report = large.get(source) or {}
            functions = report.get("functions") or []
            for function in functions:
                total_flagged += 1
                if "large_function" not in (function.get("bottlenecks") or []):
                    problems.append("%s: large_function flag missing" % function.get("name"))
        wanted = stress_expected.get("functions_with_large_function", 30)
        if total_flagged != wanted:
            problems.append("flagged %d functions, expected %d" % (total_flagged, wanted))
        self.add(
            "C7",
            "Large-function stress mode flags every defined function",
            not problems,
            "; ".join(problems[:12]),
        )

        limited_expected = self.manifest.get("bottleneck", {}).get(
            "analysis_limit_stress", {}
        )
        limited = self.bottlenecks.get("limited") or {}
        problems = []
        limited_total = 0
        loads_total = 0
        for source in self.module_sources:
            report = limited.get(source) or {}
            summary = report.get("summary") or {}
            limited_total += summary.get("analysis_limited_functions", 0)
            loads_total += summary.get("points_to_loads", 0)
            for function in report.get("functions") or []:
                if not function.get("analysis_limit"):
                    problems.append("%s: analysis_limit false" % function.get("name"))
                if "points_to_unknown" in (function.get("bottlenecks") or []):
                    problems.append("%s: impossible points_to_unknown" % function.get("name"))
        wanted = limited_expected.get("analysis_limited_functions", 30)
        if limited_total != wanted:
            problems.append("analysis limited %d, expected %d" % (limited_total, wanted))
        if loads_total != limited_expected.get("points_to_loads", 0):
            problems.append("points-to loads %d, expected 0" % loads_total)
        self.add(
            "C7",
            "Analysis-limit stress mode marks every function as limited",
            not problems,
            "; ".join(problems[:12]),
        )

    def check_c8(self):
        summaries = self.determinism.get("summaries") or {}
        problems = [source for source in self.module_sources if not summaries.get(source)]
        self.add(
            "C8",
            "Re-emitting every summary is byte-identical",
            not problems,
            "non-deterministic=%s" % sorted(problems),
        )
        self.add(
            "C8",
            "Re-running the index is byte-identical",
            bool(self.determinism.get("index")),
            "index determinism=%s" % self.determinism.get("index"),
        )

    def check_c9(self):
        stats_by_module = self.artifacts.get("apply_stats") or {}

        expected = {}
        for call in self.manifest.get("indirect_calls", []):
            if call.get("index_resolution") == "unresolved":
                continue
            targets = sorted(call.get("targets") or [])
            # Multi-target calls may use either a pointer-comparison chain or,
            # when the target comes from an exact array table, an index switch.
            kinds = ("direct",) if len(targets) == 1 else ("guarded", "switch")
            expected[call["caller"]] = (kinds, targets, call["module"])

        actual = {}
        missing_stats = []
        for source in self.module_sources:
            stats = stats_by_module.get(source)
            if not stats:
                missing_stats.append(source)
                continue
            for call in stats.get("transformed") or []:
                caller = call.get("caller")
                actual[caller] = (
                    call.get("kind"),
                    sorted(call.get("targets") or []),
                    source,
                )
        self.add(
            "C9",
            "Every module produced apply statistics",
            not missing_stats,
            "missing=%s" % missing_stats,
        )

        self.add(
            "C9",
            "Exactly the %d exact resolved calls were transformed"
            % len(expected),
            set(actual) == set(expected),
            "missing=%s, unexpected=%s"
            % (sorted(set(expected) - set(actual)), sorted(set(actual) - set(expected))),
        )

        kind_problems = []
        target_problems = []
        module_problems = []
        for caller, (wanted_kinds, wanted_targets, wanted_module) in expected.items():
            if caller not in actual:
                continue
            kind, targets, module = actual[caller]
            if kind not in wanted_kinds:
                kind_problems.append(
                    "%s: %s not in %s"
                    % (caller, kind, "/".join(wanted_kinds))
                )
            if targets != wanted_targets:
                target_problems.append("%s: %s != %s" % (caller, targets, wanted_targets))
            if module != wanted_module:
                module_problems.append("%s: %s != %s" % (caller, module, wanted_module))
        self.add(
            "C9",
            "Transformation kind matches target cardinality",
            not kind_problems,
            "; ".join(kind_problems),
        )
        self.add(
            "C9",
            "Transformed target lists match the index plan",
            not target_problems,
            "; ".join(target_problems[:12]),
        )

        expected_skipped = {
            call["caller"]: "unresolved"
            for call in self.manifest.get("indirect_calls", [])
            if call.get("index_resolution") == "unresolved"
        }
        actual_skipped = {}
        for source in self.module_sources:
            stats = stats_by_module.get(source) or {}
            for call in stats.get("skipped") or []:
                actual_skipped[call.get("caller")] = call.get("reason")
        self.add(
            "C9",
            "Unresolved calls were left untouched",
            actual_skipped == expected_skipped,
            "missing=%s, unexpected=%s"
            % (
                sorted(set(expected_skipped) - set(actual_skipped)),
                sorted(set(actual_skipped) - set(expected_skipped)),
            ),
        )

    def check_c10(self):
        execution = self.artifacts.get("execution") or {}
        baseline = execution.get("baseline") or {}
        optimized = execution.get("optimized") or {}
        expected_stdout = (self.manifest.get("program") or {}).get(
            "expected_stdout", ""
        )
        baseline_stdout = baseline.get("stdout") or ""
        optimized_stdout = optimized.get("stdout") or ""

        self.add(
            "C10",
            "Baseline executable exits successfully",
            baseline.get("returncode") == 0,
            "returncode=%s, stderr=%s"
            % (baseline.get("returncode"), (baseline.get("stderr") or "")[-200:]),
        )
        self.add(
            "C10",
            "Baseline output matches the golden checksum",
            baseline.get("returncode") == 0
            and baseline_stdout.strip() == expected_stdout.strip(),
            "got %r, expected %r"
            % (baseline_stdout.strip(), expected_stdout.strip()),
        )
        self.add(
            "C10",
            "Optimized executable exits successfully",
            optimized.get("returncode") == 0,
            "returncode=%s, stderr=%s"
            % (optimized.get("returncode"), (optimized.get("stderr") or "")[-200:]),
        )
        self.add(
            "C10",
            "Optimized output equals baseline output",
            baseline.get("returncode") == 0
            and optimized.get("returncode") == 0
            and baseline_stdout == optimized_stdout,
            "baseline=%r optimized=%r"
            % (baseline_stdout.strip(), optimized_stdout.strip()),
        )

    def check_c11(self):
        expectations = self.manifest.get("import") or {}
        import_module = expectations.get("module", "app.c")
        import_stats = (self.artifacts.get("import_stats") or {}).get(
            import_module
        ) or {}
        post = (self.artifacts.get("summaries_post") or {}).get(
            import_module
        ) or {}

        expected_functions = {
            (entry.get("name"), entry.get("module"))
            for entry in expectations.get("functions", [])
        }
        expected_globals = {
            (entry.get("name"), entry.get("module"))
            for entry in expectations.get("globals", [])
        }
        expected_declarations = set(expectations.get("declarations") or [])
        expected_function_names = {name for name, _ in expected_functions}
        expected_redirected = {
            (call["caller"], call["callee"])
            for call in self.manifest.get("direct_calls", [])
            if call["callee"] in expected_function_names
            and self.function_module.get(call["caller"]) == import_module
        }
        expected_global_clones = {
            "__cir_import_%s_%s" % (module, name)
            for name, module in expected_globals
        }

        skipped = import_stats.get("skipped") or []
        counts = import_stats.get("counts") or {}
        self.add(
            "C11",
            "Import statistics are present and no candidate was skipped",
            bool(import_stats)
            and not skipped
            and counts.get("skipped", 0) == 0
            and counts.get("functions", 0) == len(expected_functions),
            "present=%s, skipped=%s, counts=%s"
            % (bool(import_stats), skipped, counts),
        )

        actual_functions = {
            (entry.get("name"), entry.get("module")): entry
            for entry in import_stats.get("imported_functions") or []
        }
        bad_clones = [
            entry
            for (name, module), entry in actual_functions.items()
            if entry.get("clone") != "__cir_import_%s_%s" % (module, name)
        ]
        roots_ok = all(entry.get("root") for entry in actual_functions.values())
        self.add(
            "C11",
            "Imported function set, modules and clone names match",
            set(actual_functions) == expected_functions and not bad_clones and roots_ok,
            "missing=%s, unexpected=%s, bad_clones=%s, roots_ok=%s"
            % (
                sorted(expected_functions - set(actual_functions)),
                sorted(set(actual_functions) - expected_functions),
                [entry.get("clone") for entry in bad_clones],
                roots_ok,
            ),
        )

        actual_globals = {
            (entry.get("name"), entry.get("module")): entry
            for entry in import_stats.get("imported_globals") or []
        }
        bad_global_clones = [
            entry
            for (name, module), entry in actual_globals.items()
            if entry.get("clone") != "__cir_import_%s_%s" % (module, name)
        ]
        self.add(
            "C11",
            "Internal dependency globals are imported and renamed",
            set(actual_globals) == expected_globals and not bad_global_clones,
            "missing=%s, unexpected=%s, bad_clones=%s"
            % (
                sorted(expected_globals - set(actual_globals)),
                sorted(set(actual_globals) - expected_globals),
                [entry.get("clone") for entry in bad_global_clones],
            ),
        )

        actual_declarations = {
            declaration.get("name")
            for declaration in import_stats.get("declarations") or []
        }
        self.add(
            "C11",
            "External dependencies are materialized as declarations",
            actual_declarations == expected_declarations,
            "missing=%s, unexpected=%s"
            % (
                sorted(expected_declarations - actual_declarations),
                sorted(actual_declarations - expected_declarations),
            ),
        )

        redirected = import_stats.get("redirected_calls") or []
        actual_redirected = {
            (call.get("caller"), call.get("from")) for call in redirected
        }
        clone_by_name = {
            entry.get("name"): entry.get("clone")
            for entry in actual_functions.values()
        }
        bad_targets = [
            call
            for call in redirected
            if call.get("to") != clone_by_name.get(call.get("from"))
        ]
        self.add(
            "C11",
            "Direct calls are redirected to the local clones",
            actual_redirected == expected_redirected and not bad_targets,
            "missing=%s, unexpected=%s, bad_targets=%s"
            % (
                sorted(expected_redirected - actual_redirected),
                sorted(actual_redirected - expected_redirected),
                [(call.get("from"), call.get("to")) for call in bad_targets],
            ),
        )

        post_functions = {
            function.get("name")
            for function in post.get("functions") or []
            if not function.get("is_declaration")
        }
        post_direct = (post.get("call_graph") or {}).get("direct") or []
        post_callees = {edge.get("callee") for edge in post_direct}
        post_globals = {global_.get("name") for global_ in post.get("globals") or []}
        remaining_definitions = {
            name for name in post_functions if name.startswith("__cir_import_")
        }
        remaining_calls = post_callees & expected_function_names
        missing_global_clones = expected_global_clones - post_globals
        self.add(
            "C11",
            "Imported definitions are inlined away and renamed globals survive",
            bool(post)
            and not remaining_definitions
            and not remaining_calls
            and not missing_global_clones,
            "post=%s, remaining_definitions=%s, remaining_calls=%s, missing_global_clones=%s"
            % (
                bool(post),
                sorted(remaining_definitions),
                sorted(remaining_calls),
                sorted(missing_global_clones),
            ),
        )

        post_indirect = (post.get("call_graph") or {}).get("indirect") or []
        problems = []
        for expected in expectations.get("post_resolved_indirect") or []:
            caller = expected.get("caller")
            wanted = set(expected.get("targets") or [])
            edge = next(
                (edge for edge in post_indirect if edge.get("caller") == caller),
                None,
            )
            actual = set(edge.get("targets") or []) if edge else set()
            if not edge or not edge.get("resolved") or actual != wanted:
                problems.append("%s: got %s" % (caller, sorted(actual)))
        self.add(
            "C11",
            "Inlining exposes new resolvable indirect targets",
            bool(post) and not problems,
            "; ".join(problems),
        )

    def check_c12(self):
        expectations = self.manifest.get("post_apply") or {}
        import_module = (self.manifest.get("import") or {}).get(
            "module", "app.c"
        )
        index_post = self.artifacts.get("index_post") or {}
        apply_post = (self.artifacts.get("apply_post_stats") or {}).get(
            import_module
        ) or {}
        final = (self.artifacts.get("summaries_final") or {}).get(
            import_module
        ) or {}

        caller = expectations.get("caller")
        target = expectations.get("target")
        remaining = set(expectations.get("remaining_unresolved") or [])
        expected_resolved = expectations.get("index_resolved", 1)
        expected_transformed = expectations.get("transformed", 1)

        post_indirect = (index_post.get("call_graph") or {}).get("indirect") or []
        edge = next(
            (edge for edge in post_indirect if edge.get("caller") == caller),
            None,
        )
        resolved_count = sum(1 for edge in post_indirect if edge.get("resolved"))
        edge_target_names = {
            entry.get("name") if isinstance(entry, dict) else entry
            for entry in (edge.get("targets") or []) if edge
        }
        self.add(
            "C12",
            "Post-inline index resolves the exposed call",
            edge is not None
            and edge.get("resolved") is True
            and bool(edge.get("targets_exact"))
            and edge_target_names == {target}
            and resolved_count == expected_resolved,
            "edge=%s, resolved_count=%s"
            % (
                None
                if edge is None
                else (edge.get("resolved"), edge.get("targets_exact"), edge.get("targets")),
                resolved_count,
            ),
        )

        transformed = apply_post.get("transformed") or []
        skipped = apply_post.get("skipped") or []
        counts = apply_post.get("counts") or {}
        expected_entry = any(
            entry.get("caller") == caller
            and entry.get("kind") == "direct"
            and set(entry.get("targets") or []) == {target}
            for entry in transformed
        )
        skipped_ok = all(
            any(
                entry.get("caller") == name
                and entry.get("reason") == "unresolved"
                for entry in skipped
            )
            for name in remaining
        )
        self.add(
            "C12",
            "Second apply devirtualizes exactly the exposed call",
            len(transformed) == expected_transformed
            and expected_entry
            and counts.get("direct", 0) == expected_transformed
            and skipped_ok,
            "transformed=%s, counts=%s, skipped=%s"
            % (
                [(entry.get("caller"), entry.get("kind")) for entry in transformed],
                counts,
                [(entry.get("caller"), entry.get("reason")) for entry in skipped],
            ),
        )

        final_direct = (final.get("call_graph") or {}).get("direct") or []
        final_indirect = (final.get("call_graph") or {}).get("indirect") or []
        has_direct = any(
            edge.get("caller") == caller and edge.get("callee") == target
            for edge in final_direct
        )
        caller_indirect = [
            edge for edge in final_indirect if edge.get("caller") == caller
        ]
        self.add(
            "C12",
            "Final CIR calls the target directly and keeps no indirect call",
            bool(final) and has_direct and not caller_indirect,
            "direct=%s, indirect_for_caller=%s"
            % (has_direct, [(edge.get("resolved"), edge.get("targets")) for edge in caller_indirect]),
        )

        unresolved_ok = all(
            any(
                edge.get("caller") == name
                and edge.get("resolved") is False
                for edge in final_indirect
            )
            for name in remaining
        )
        self.add(
            "C12",
            "Negative control remains unresolved after re-index",
            bool(final) and unresolved_ok,
            "remaining_unresolved=%s" % sorted(remaining),
        )

    def check_c13(self):
        expectations = self.manifest.get("linkage") or {}
        index = self.index or {}
        weak_name = expectations.get("weak_function")
        weak_module = expectations.get("weak_module")
        internalize_module = expectations.get("internalize_module", "support.c")
        expected_internalize = {
            (entry.get("name"), entry.get("kind"))
            for entry in expectations.get("internalize") or []
        }

        self.add(
            "C13",
            "Summaries are ABI-compatible",
            bool(index) and index.get("abi_compatible") is True,
            "abi_compatible=%s" % index.get("abi_compatible"),
        )

        symbols = self.index_symbols()
        weak_symbol = symbols.get(weak_name) or {}
        prevailing = label(weak_symbol.get("prevailing_definition"))
        weak_ok = (
            weak_symbol.get("linkage") == "weak"
            and weak_symbol.get("strong_definitions", 0) == 0
            and weak_symbol.get("weak_definitions", 0) == 1
            and weak_symbol.get("multiple_definitions") is False
            and prevailing == label(weak_module)
        )
        self.add(
            "C13",
            "Weak definitions resolve to a deterministic prevailing definition",
            weak_ok,
            "%s: linkage=%s strong=%s weak=%s prevailing=%s multiple=%s"
            % (
                weak_name,
                weak_symbol.get("linkage"),
                weak_symbol.get("strong_definitions"),
                weak_symbol.get("weak_definitions"),
                prevailing,
                weak_symbol.get("multiple_definitions"),
            ),
        )

        plan = self.plan_for_module(internalize_module)
        actual_internalize = {
            (entry.get("name"), entry.get("kind"))
            for entry in plan.get("internalize") or []
        }
        self.add(
            "C13",
            "Index internalizes exactly the safe hidden symbols",
            actual_internalize == expected_internalize,
            "missing=%s, unexpected=%s"
            % (
                sorted(expected_internalize - actual_internalize),
                sorted(actual_internalize - expected_internalize),
            ),
        )

        stats = (self.artifacts.get("internalize_stats") or {}).get(
            internalize_module
        ) or {}
        actual_internalized = {
            (entry.get("name"), entry.get("kind"))
            for entry in stats.get("internalized") or []
        }
        counts = stats.get("counts") or {}
        expected_functions = sum(
            1 for _, kind in expected_internalize if kind == "function"
        )
        expected_globals = sum(
            1 for _, kind in expected_internalize if kind == "global"
        )
        self.add(
            "C13",
            "Internalization pass applies the plan",
            actual_internalized == expected_internalize
            and counts.get("functions", 0) == expected_functions
            and counts.get("globals", 0) == expected_globals
            and not (stats.get("skipped") or []),
            "internalized=%s, counts=%s, skipped=%s"
            % (
                sorted(actual_internalized),
                counts,
                stats.get("skipped"),
            ),
        )

        final = (self.artifacts.get("summaries_final") or {}).get(
            internalize_module
        ) or {}
        final_functions = {f.get("name"): f for f in final.get("functions") or []}
        final_globals = {g.get("name"): g for g in final.get("globals") or []}
        problems = []
        for name, kind in expected_internalize:
            table = final_functions if kind == "function" else final_globals
            entry = table.get(name) or {}
            if entry.get("linkage") != "internal":
                problems.append("%s: %s" % (name, entry.get("linkage")))
        self.add(
            "C13",
            "Final CIR carries internal linkage for internalized symbols",
            bool(final) and not problems,
            "; ".join(problems),
        )

        excluded = expectations.get("internalize_excluded") or []
        excluded_problems = []
        for name in excluded:
            symbol = symbols.get(name) or {}
            if not symbol.get("cross_module_referenced") or (
                name,
                "function",
            ) in actual_internalize:
                excluded_problems.append(
                    "%s: cross_module_referenced=%s"
                    % (name, symbol.get("cross_module_referenced"))
                )
        self.add(
            "C13",
            "Cross-module-referenced hidden symbols are not internalized",
            not excluded_problems,
            "; ".join(excluded_problems),
        )

        modules = index.get("modules") or []
        id_problems = [
            "%s != %s" % (module.get("id"), label(module.get("path")))
            for module in modules
            if not module.get("id") or module.get("id") != label(module.get("path"))
        ]
        plans_use_ids = all(
            "/" not in (plan.get("module") or "")
            for plan in index.get("plans") or []
        )
        self.add(
            "C13",
            "Plans use stable module IDs instead of absolute paths",
            bool(modules) and not id_problems and plans_use_ids,
            "id_problems=%s, plans_use_ids=%s"
            % (id_problems, plans_use_ids),
        )

        candidates = [
            candidate
            for plan in index.get("plans") or []
            for candidate in plan.get("import_candidates") or []
        ]
        self.add(
            "C13",
            "Profile-guided import keeps only hot candidates",
            index.get("profile_guided") is True
            and bool(candidates)
            and all(candidate.get("calls", 0) > 0 for candidate in candidates),
            "profile_guided=%s, candidates=%s"
            % (
                index.get("profile_guided"),
                [
                    (candidate.get("callee"), candidate.get("calls"))
                    for candidate in candidates
                ],
            ),
        )

        cache = self.artifacts.get("cache") or {}
        expected_modules = len(self.module_sources)
        self.add(
            "C13",
            "Per-TU artifact cache accounts for every module",
            cache.get("enabled") is True
            and cache.get("hits", 0) + cache.get("misses", 0) == expected_modules,
            "cache=%s, modules=%s" % (cache, expected_modules),
        )

    # ------------------------------------------------------------------
    # Metrics, scoring and report data
    # ------------------------------------------------------------------

    def compute_metrics(self):
        summary_resolved = 0
        summary_unresolved = 0
        for expected in self.manifest.get("indirect_calls", []):
            edge = self.summary_indirect_edge(expected["module"], expected["caller"])
            if edge is not None and edge.get("resolved"):
                summary_resolved += 1
            else:
                summary_unresolved += 1

        index_edges = self.index_indirect_edges()
        index_resolved = sum(1 for edge in index_edges if edge.get("resolved"))
        resolution_counts = {}
        for edge in index_edges:
            mode = edge.get("resolution") or "unresolved"
            resolution_counts[mode] = resolution_counts.get(mode, 0) + 1

        direct_edges = self.index_direct_edges()
        direct_kinds = {}
        for edge in direct_edges:
            kind = edge.get("kind") or "unknown"
            direct_kinds[kind] = direct_kinds.get(kind, 0) + 1

        inline = sum(
            len(plan.get("inline_candidates") or []) for plan in self.index_plans()
        )

        external_calls = 0
        for source in self.module_sources:
            external_calls += sum(
                f.get("external_calls", 0)
                for f in self.module_summary(source).get("functions", [])
            )

        natural = self.bottlenecks.get("natural") or {}
        pts_loads = sum(
            (natural.get(source) or {}).get("summary", {}).get("points_to_loads", 0)
            for source in self.module_sources
        )
        pts_unknown = sum(
            (natural.get(source) or {}).get("summary", {}).get("points_to_unknown", 0)
            for source in self.module_sources
        )
        functions_with_bottlenecks = sum(
            (natural.get(source) or {}).get("summary", {}).get(
                "functions_with_bottlenecks", 0
            )
            for source in self.module_sources
        )

        defined = set()
        for source in self.module_sources:
            for function in self.module_summary(source).get("functions", []):
                if not function.get("is_declaration"):
                    defined.add(function.get("name"))

        apply_stats = self.artifacts.get("apply_stats") or {}
        applied_direct = 0
        applied_guarded = 0
        applied_skipped = 0
        for source in self.module_sources:
            counts = (apply_stats.get(source) or {}).get("counts") or {}
            applied_direct += counts.get("direct", 0)
            applied_guarded += counts.get("guarded", 0)
            applied_skipped += counts.get("skipped", 0)
        execution = self.artifacts.get("execution") or {}

        import_module = (self.manifest.get("import") or {}).get(
            "module", "app.c"
        )
        import_stats = (self.artifacts.get("import_stats") or {}).get(
            import_module
        ) or {}
        import_counts = import_stats.get("counts") or {}
        post = (self.artifacts.get("summaries_post") or {}).get(
            import_module
        ) or {}
        expected_import_names = {
            entry.get("name")
            for entry in (self.manifest.get("import") or {}).get("functions", [])
        }
        post_direct = (post.get("call_graph") or {}).get("direct") or []
        post_callees = {edge.get("callee") for edge in post_direct}
        post_functions = {
            function.get("name")
            for function in post.get("functions") or []
            if not function.get("is_declaration")
        }
        post_globals = {global_.get("name") for global_ in post.get("globals") or []}

        index_post = self.artifacts.get("index_post") or {}
        post_indirect = (index_post.get("call_graph") or {}).get("indirect") or []
        post_apply = (self.artifacts.get("apply_post_stats") or {}).get(
            import_module
        ) or {}
        post_apply_counts = post_apply.get("counts") or {}
        final = (self.artifacts.get("summaries_final") or {}).get(
            import_module
        ) or {}
        final_indirect = (final.get("call_graph") or {}).get("indirect") or []
        final_direct = (final.get("call_graph") or {}).get("direct") or []
        post_apply_expected = self.manifest.get("post_apply") or {}

        index_symbol_section = self.index.get("symbols") or {}
        weak_symbols = sum(
            1
            for symbol in index_symbol_section.get("external_functions") or []
            if symbol.get("weak_definitions", 0) > 0
        )
        internalize_candidates = sum(
            len(plan.get("internalize") or [])
            for plan in self.index.get("plans") or []
        )
        internalize_stats = self.artifacts.get("internalize_stats") or {}
        internalized_functions = 0
        internalized_globals = 0
        for stats in internalize_stats.values():
            counts = (stats or {}).get("counts") or {}
            internalized_functions += counts.get("functions", 0)
            internalized_globals += counts.get("globals", 0)
        index_symbols_by_name = {
            symbol.get("name"): symbol
            for symbol in index_symbol_section.get("external_functions") or []
        }
        excluded_hidden = sum(
            1
            for name in (self.manifest.get("linkage") or {}).get(
                "internalize_excluded", []
            )
            if (index_symbols_by_name.get(name) or {}).get(
                "cross_module_referenced"
            )
        )

        return {
            "modules": len(self.module_sources),
            "defined_functions": len(defined),
            "direct_edges": len(direct_edges),
            "indirect_edges": len(index_edges),
            "summary_resolved": summary_resolved,
            "summary_unresolved": summary_unresolved,
            "index_resolved": index_resolved,
            "index_unresolved": len(index_edges) - index_resolved,
            "index_exact": sum(
                1 for edge in index_edges if edge.get("targets_exact")
            ),
            "newly_resolved": sum(
                1 for edge in index_edges if edge.get("newly_resolved")
            ),
            "inline_candidates": inline,
            "expected_inline_candidates": len(self.expected_inline_candidates()),
            "external_calls_per_tu": external_calls,
            "points_to_loads": pts_loads,
            "points_to_unknown": pts_unknown,
            "functions_with_bottlenecks": functions_with_bottlenecks,
            "apply_direct": applied_direct,
            "apply_guarded": applied_guarded,
            "apply_skipped": applied_skipped,
            "imported_functions": import_counts.get("functions", 0),
            "imported_globals": import_counts.get("globals", 0),
            "import_declarations": import_counts.get("declarations", 0),
            "redirected_calls": import_counts.get("redirected_calls", 0),
            "import_skipped": import_counts.get("skipped", 0),
            "post_calls_to_import_candidates": len(
                post_callees & expected_import_names
            ),
            "post_imported_definitions": len(
                {
                    name
                    for name in post_functions
                    if name.startswith("__cir_import_")
                }
            ),
            "post_imported_globals": len(
                {
                    name
                    for name in post_globals
                    if name.startswith("__cir_import_")
                }
            ),
            "post_index_resolved": sum(
                1 for edge in post_indirect if edge.get("resolved")
            ),
            "post_apply_direct": post_apply_counts.get("direct", 0),
            "post_apply_skipped": post_apply_counts.get("skipped", 0),
            "final_remaining_indirect": sum(
                1 for edge in final_indirect if not edge.get("resolved")
            ),
            "final_direct_to_target": int(
                any(
                    edge.get("caller") == post_apply_expected.get("caller")
                    and edge.get("callee") == post_apply_expected.get("target")
                    for edge in final_direct
                )
            ),
            "abi_compatible": bool(self.index.get("abi_compatible")),
            "profile_guided": bool(self.index.get("profile_guided")),
            "cache_hits": (self.artifacts.get("cache") or {}).get("hits", 0),
            "weak_symbols": weak_symbols,
            "internalize_candidates": internalize_candidates,
            "internalized_functions": internalized_functions,
            "internalized_globals": internalized_globals,
            "excluded_hidden": excluded_hidden,
            "execution_match": bool(execution.get("match")),
            "golden_match": bool(execution.get("golden_match")),
            "resolution_counts": resolution_counts,
            "direct_kind_counts": direct_kinds,
        }

    def grade(self):
        for method in (
            self.check_c1,
            self.check_c2,
            self.check_c3,
            self.check_c4,
            self.check_c5,
            self.check_c6,
            self.check_c7,
            self.check_c8,
            self.check_c9,
            self.check_c10,
            self.check_c11,
            self.check_c12,
            self.check_c13,
        ):
            method()

        criteria = []
        total_score = 0.0
        total_weight = 0.0
        for definition in self.rubric.get("criteria", []):
            criterion = definition["id"]
            checks = self.checks.get(criterion) or []
            if not checks:
                raise ValueError("no checks generated for criterion %s" % criterion)
            passed = sum(1 for check in checks if check["passed"])
            weight = float(definition["weight"])
            score = weight * passed / len(checks)
            criteria.append(
                {
                    "id": criterion,
                    "title": definition.get("title", criterion),
                    "weight": weight,
                    "critical": bool(definition.get("critical")),
                    "checks_passed": passed,
                    "checks_total": len(checks),
                    "score": round(score, 2),
                    "checks": checks,
                }
            )
            total_score += score
            total_weight += weight

        percent = 100.0 * total_score / total_weight if total_weight else 0.0
        critical_failure = any(
            criterion["critical"]
            and criterion["checks_passed"] < criterion["checks_total"]
            for criterion in criteria
        )
        cap = float(self.rubric.get("critical_failure_cap", 59.0))
        grade_percent = min(percent, cap) if critical_failure else percent
        scale = sorted(
            self.rubric.get("grade_scale")
            or [{"min": 0, "grade": "F", "label": "fail"}],
            key=lambda entry: entry["min"],
            reverse=True,
        )
        grade = scale[-1]
        for entry in scale:
            if grade_percent + 1e-9 >= entry["min"]:
                grade = entry
                break

        failures = []
        for criterion in criteria:
            for check in criterion["checks"]:
                if not check["passed"]:
                    failures.append(
                        {
                            "criterion": criterion["id"],
                            "check": check["id"],
                            "description": check["description"],
                            "detail": check["detail"],
                        }
                    )

        return {
            "schema": "cir-experiment-results",
            "version": 1,
            "score": {
                "points": round(total_score, 2),
                "max_points": round(total_weight, 2),
                "percent": round(percent, 2),
                "grade_percent": round(grade_percent, 2),
                "critical_failure": critical_failure,
                "critical_failure_cap": cap,
                "grade": grade.get("grade"),
                "grade_label": grade.get("label"),
            },
            "criteria": criteria,
            "metrics": self.compute_metrics(),
            "failures": failures,
            "determinism": self.determinism,
        }


def grade(manifest, rubric, artifacts):
    return Grader(manifest, rubric, artifacts).grade()
