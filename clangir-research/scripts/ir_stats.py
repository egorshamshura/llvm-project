#!/usr/bin/env python3
"""Collect descriptive statistics from CIR (.cir) and LLVM IR (.ll) files.

Usage:
  python3 ir_stats.py CIR  file1.cir [file2.cir ...]
  python3 ir_stats.py LLVM file1.ll  [file2.ll ...]

Outputs JSON lines per function plus a summary to stderr.
The operation counts are approximate (textual), which is enough for corpus
triage: e.g. deciding whether a function fits CIR points-to limits (5000 ops).
"""

import json
import re
import sys
from collections import Counter

CIR_OP = re.compile(r"(?<![!#])cir\.([a-z_][A-Za-z0-9_]*)")
CIR_FUNC = re.compile(r"\bcir\.func\b.*?@(\"[^\"]+\"|[A-Za-z_.$][\w.$]*)")
LLVM_FUNC = re.compile(r"^define\b.*?@(\"[^\"]+\"|[A-Za-z_.$][\w.$]*)")
LLVM_OPS = [
    "alloca", "load", "store", "getelementptr", "call", "invoke", "br",
    "switch", "phi", "icmp", "fcmp", "select", "atomicrmw", "cmpxchg",
]

# CIR ops that matter for the optimization-opportunity research.
INTERESTING = {
    "alloca", "load", "store", "ptr_stride", "get_member", "cast", "call",
    "invoke", "for", "while", "do", "if", "switch", "scope", "ternary",
    "select", "cmp", "binop", "unary", "return", "yield", "break",
    "continue", "lifetime.start", "lifetime.end", "memcpy", "memset",
    "vec.insert", "vec.extract", "atomic", "va_arg", "try", "catch",
}


def split_functions(text, kind):
    """Yield (name, signature, body_lines) for top-level functions."""
    lines = text.splitlines()
    i = 0
    while i < len(lines):
        line = lines[i]
        m = CIR_FUNC.search(line) if kind == "CIR" else LLVM_FUNC.search(line)
        if not m:
            i += 1
            continue
        name = m.group(1).strip('"')
        sig = line
        body = []
        depth = line.count("{") - line.count("}")
        if depth <= 0 and kind == "CIR":
            # Declaration (no body) or single-line function.
            i += 1
            continue
        i += 1
        while i < len(lines) and depth > 0:
            body.append(lines[i])
            depth += lines[i].count("{") - lines[i].count("}")
            i += 1
        yield name, sig, body


def cir_function_stats(name, sig, body):
    ops = Counter()
    named_allocas = 0
    total_allocas = 0
    indirect_calls = 0
    direct_calls = 0
    for line in body:
        ops.update(CIR_OP.findall(line))
        stripped = line.strip()
        if "cir.alloca" in stripped:
            total_allocas += 1
            if re.search(r'cir\.alloca\s+"[^"]+"', stripped):
                named_allocas += 1
        if "cir.call" in stripped:
            # Direct call: callee is @symbol; indirect: callee is %value.
            if re.search(r"cir\.call\s+@", stripped):
                direct_calls += 1
            elif re.search(r"cir\.call\s+%", stripped):
                indirect_calls += 1
    n_ops = sum(ops.values())
    return {
        "ir": "CIR",
        "func": name,
        "ops_total": n_ops,
        "ptr_typed_args": sig.count("!cir.ptr"),
        "n_alloca": total_allocas,
        "n_named_alloca": named_allocas,
        "n_load": ops["load"],
        "n_store": ops["store"],
        "n_ptr_stride": ops["ptr_stride"],
        "n_get_member": ops["get_member"],
        "n_cast": ops["cast"],
        "n_call": direct_calls,
        "n_indirect_call": indirect_calls,
        "n_for": ops["for"],
        "n_while": ops["while"],
        "n_do": ops["do"],
        "n_if": ops["if"],
        "n_switch": ops["switch"],
        "n_scope": ops["scope"],
        "n_lifetime": ops["lifetime.start"] + ops["lifetime.end"],
        "fits_pts_5k": n_ops <= 5000,
        "op_hist": dict(ops.most_common(25)),
    }


def llvm_function_stats(name, sig, body):
    ops = Counter()
    named_allocas = 0
    total_allocas = 0
    indirect_calls = 0
    direct_calls = 0
    for line in body:
        s = line.strip()
        for op in LLVM_OPS:
            if re.search(r"\b" + op + r"\b", s):
                ops[op] += 1
        if re.search(r"\balloca\b", s):
            total_allocas += 1
            if re.match(r"%[A-Za-z_.][\w.$]*\s*=", s):
                named_allocas += 1
        if re.search(r"\bcall\b", s):
            if re.search(r"\bcall\b[^@%]*@", s):
                direct_calls += 1
            elif re.search(r"\bcall\b[^@%]*%", s):
                indirect_calls += 1
    return {
        "ir": "LLVM",
        "func": name,
        "ops_total": sum(ops.values()),
        "n_alloca": total_allocas,
        "n_named_alloca": named_allocas,
        "n_load": ops["load"],
        "n_store": ops["store"],
        "n_gep": ops["getelementptr"],
        "n_call": direct_calls,
        "n_indirect_call": indirect_calls,
        "n_br": ops["br"],
        "n_switch": ops["switch"],
        "n_phi": ops["phi"],
        "n_icmp": ops["icmp"] + ops["fcmp"],
        "op_hist": dict(ops.most_common(25)),
    }


def main():
    if len(sys.argv) < 3:
        sys.exit(__doc__)
    kind = sys.argv[1].upper()
    files = sys.argv[2:]
    stats = []
    for path in files:
        try:
            with open(path, "r", errors="replace") as f:
                text = f.read()
        except OSError as e:
            print(f"warning: {e}", file=sys.stderr)
            continue
        for name, sig, body in split_functions(text, kind):
            if kind == "CIR":
                stats.append(cir_function_stats(name, sig, body))
            else:
                stats.append(llvm_function_stats(name, sig, body))
    for s in stats:
        print(json.dumps(s, sort_keys=True))
    if stats:
        total = len(stats)
        fits = sum(1 for s in stats if s.get("fits_pts_5k", True))
        named = sum(s["n_named_alloca"] for s in stats)
        allocas = sum(s["n_alloca"] for s in stats)
        ind = sum(s["n_indirect_call"] for s in stats)
        print(
            f"SUMMARY kind={kind} files={len(files)} functions={total} "
            f"fits_pts_5k={fits} ({100.0 * fits / total:.1f}%) "
            f"named_allocas={named}/{allocas} indirect_calls={ind}",
            file=sys.stderr,
        )


if __name__ == "__main__":
    main()
