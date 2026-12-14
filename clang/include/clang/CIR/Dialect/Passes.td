//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#ifndef CLANG_CIR_DIALECT_PASSES_TD
#define CLANG_CIR_DIALECT_PASSES_TD

include "mlir/Pass/PassBase.td"

def CIRCanonicalize : Pass<"cir-canonicalize"> {
  let summary = "Performs CIR canonicalization";
  let description = [{
    Perform canonicalizations on CIR and removes some redundant operations.

    This pass performs basic cleanup and canonicalization transformations that
    are not intended to affect CIR-to-source fidelity and high-level code
    analysis passes. Example transformations performed in this pass include
    empty scope cleanup, trivial `try` cleanup, redundant branch cleanup, etc.
    Those more "heavyweight" transformations and those transformations that
    could significantly affect CIR-to-source fidelity are performed in the
    `cir-simplify` pass.
  }];

  let constructor = "mlir::createCIRCanonicalizePass()";
  let dependentDialects = ["cir::CIRDialect"];
}

def CIRFoldEmptyBranches : Pass<"cir-fold-empty-branches"> {
  let summary = "Removes blocks that contain only an unconditional branch";
  let description = [{
    Removes every non-entry block that has no arguments, contains only a
    `cir.br`, and is the only predecessor of the `cir.br` destination. Each
    predecessor of such a block branches directly to the `cir.br`
    destination, passing the operands the `cir.br` passed.

    A `cir.br` with a `loop_id` is never removed, so loop metadata is
    preserved. No operations other than `cir.br` are erased.
  }];

  let constructor = "mlir::createCIRFoldEmptyBranchesPass()";
  let dependentDialects = ["cir::CIRDialect"];
}

def CIRForwardReturnSlot
    : Pass<"cir-forward-return-slot", "cir::FuncOp"> {
  let summary = "Return the value stored to the return slot directly";
  let description = [{
    In a function with a single `cir.return` of a value loaded from its
    `return_slot` alloca, returns the stored value instead and erases the load
    and the store. The store must either be the slot's only other use and
    reach the load through a chain of single predecessors, or immediately
    precede the load. The slot is erased once unused. Volatile and atomic
    accesses and record, array and complex slots are left alone.
  }];

  let constructor = "mlir::createCIRForwardReturnSlotPass()";
  let dependentDialects = ["cir::CIRDialect"];
}

def CIRSimplify : Pass<"cir-simplify"> {
  let summary = "Performs CIR simplification and code optimization";
  let description = [{
    The pass performs semantics-preserving code simplifications and optimizations
    on CIR while maintaining strict program correctness.

    Unlike the `cir-canonicalize` pass, these transformations may reduce the IR's
    structural similarity to the original source code as a trade-off for improved
    code quality. This can affect debugging fidelity by altering intermediate
    representations of folded expressions, hoisted operations, and other
    optimized constructs.

    Example transformations include ternary expression folding and code hoisting
    while preserving program semantics.
  }];
  let constructor = "mlir::createCIRSimplifyPass()";
  let dependentDialects = ["cir::CIRDialect"];
}

def CIRBottleneckReport : Pass<"cir-bottleneck-report", "mlir::ModuleOp"> {
  let summary = "Reports CIR optimization bottlenecks as JSON";
  let description = [{
    Scans the CIR module and reports, per function and in aggregate, the places
    where optimization is currently blocked or where the high-level information
    in CIR is not yet exploited.

    The report is meant as the first stage of a cross-module (ThinLTO-like)
    pipeline: it turns analysis gaps into machine-readable data that an agent
    or a later summary/index pass can consume. Tracked bottlenecks:

    - `analysis_limit`: the function is larger than the points-to analysis
      operation limit, so the analysis gives up and every pointer is unknown.
    - `points_to_unknown`: most loaded pointers have an unknown points-to set,
      usually because they come from arguments, globals, malloc or calls.
    - `unresolved_indirect_call`: an indirect `cir.call` whose targets could
      not be resolved from typed function-pointer globals or local slots.
    - `external_calls`: calls to declarations whose body/effects are unknown.
    - `large_function`: the function exceeds the configured operation count.

    For each indirect call, the pass tries to resolve the callee through the
    CIR type system: `cir.get_global` of a function, constant arrays of
    `#cir.global_view<@f>` (function-pointer tables), and local slots loaded
    from those. This is exactly the kind of information LLVM IR loses with
    opaque pointers, and it is the basis for cross-module devirtualization.
  }];

  let constructor = "mlir::createCIRBottleneckReportPass()";
  let options = [
    Option<"output", "output", "std::string", /*default=*/"\"\"",
           "Write the JSON report to this file (empty: standard output)">,
    Option<"maxFunctionOps", "max-function-ops", "unsigned",
           /*default=*/"5000",
           "Functions above this operation count exceed the CIR points-to "
           "analysis limit">,
    Option<"largeFunctionOps", "large-function-ops", "unsigned",
           /*default=*/"1000",
           "Functions above this operation count are reported as large">,
  ];
  let dependentDialects = ["cir::CIRDialect"];
}

def CIREmitSummary : Pass<"cir-emit-summary", "mlir::ModuleOp"> {
  let summary = "Emits a versioned JSON summary of a CIR module";
  let description = [{
    Emits a schema-versioned (`cir-summary` v1) JSON summary of the module:
    functions and their signatures, globals and their initializers, the record
    and type table, the call graph and the targets of indirect calls.

    This is the per-translation-unit half of a ThinLTO-like pipeline. A later
    index pass reads one summary per TU, builds a cross-module call graph and
    propagates alias/escape facts. Keeping the summary at CIR level preserves
    information LLVM IR has already lowered away: typed pointers, record field
    layouts, function-pointer signatures and source locations.
  }];

  let constructor = "mlir::createCIREmitSummaryPass()";
  let options = [
    Option<"output", "output", "std::string", /*default=*/"\"\"",
           "Write the JSON summary to this file (empty: standard output)">
  ];
  let dependentDialects = ["cir::CIRDialect"];
}

def CIRApplyIndex : Pass<"cir-apply-index", "mlir::ModuleOp"> {
  let summary = "Applies a cir-lto-index plan to this CIR module";
  let description = [{
    Reads the per-module plan embedded in a `cir-lto-index` JSON file and
    rewrites resolved indirect calls whose target sets are exact.

    A call with exactly one target becomes a direct `cir.call`. A call with
    several targets becomes a chain of pointer comparisons against the
    `cir.get_global` addresses of the targets, with direct calls in each arm.
    When the operand is a load from an exact function-pointer array slot and
    the index carries the slot order, the call becomes a `cir.switch` on the
    array index instead. `max-guarded-targets` can suppress multi-target
    rewrites that are not expected to be paired with inlining. A
    `promotion_candidates` plan (closed-world virtual call) becomes a guarded
    direct call with the original indirect call as the fallback. Calls whose
    targets are not exact, or that stay unresolved, are left untouched.
    Target declarations missing from the module are materialized from the
    type spelling carried by the index.

    This is the first stage that actually consumes the index: the analysis
    remains in the summary/index tools, while this pass only applies decisions
    that the index marked as safe.
  }];
  let constructor = "mlir::createCIRApplyIndexPass()";
  let options = [
    Option<"indexPath", "index", "std::string", /*default=*/"\"\"",
           "Path to the cir-lto-index JSON file">,
    Option<"moduleLabel", "module", "std::string", /*default=*/"\"\"",
           "Module label in the index (for example the summary file stem)">,
    Option<"statsPath", "stats", "std::string", /*default=*/"\"\"",
           "Write transformation statistics to this JSON file">,
    Option<"maxGuardedTargets", "max-guarded-targets", "unsigned",
           /*default=*/"0",
           "Skip multi-target devirtualization above this many targets "
           "(0 = no limit)">,
  ];
  let dependentDialects = ["cir::CIRDialect"];
}

def CIRImportIndex : Pass<"cir-import-index", "mlir::ModuleOp"> {
  let summary = "Imports functions listed in a cir-lto-index plan";
  let description = [{
    Reads the per-module import list embedded in a `cir-lto-index` JSON file
    and clones the selected functions from their source CIR modules into this
    module.

    The pass computes the dependency closure of every imported function from
    the source CIR: internal functions and globals are imported recursively
    and renamed with an `__cir_import_<module>_` prefix, external definitions
    are left to the linker but their declarations are materialized, and direct
    calls in this module to an imported root are redirected to the local clone.
    Imported functions get internal linkage and lose `no_inline`, so the MLIR
    inliner can inline them in the same or a later pass.

    Imported symbols are renamed to avoid duplicate definitions when the source
    module is linked in as well; the source CIR files are located through
    `cir-dir` as `<module-label>.cir`.
  }];
  let constructor = "mlir::createCIRImportIndexPass()";
  let options = [
    Option<"indexPath", "index", "std::string", /*default=*/"\"\"",
           "Path to the cir-lto-index JSON file">,
    Option<"moduleLabel", "module", "std::string", /*default=*/"\"\"",
           "Module label in the index (for example the summary file stem)">,
    Option<"cirDir", "cir-dir", "std::string", /*default=*/"\"\"",
           "Directory containing one <module-label>.cir file per source TU">,
    Option<"statsPath", "stats", "std::string", /*default=*/"\"\"",
           "Write import statistics to this JSON file">,
  ];
  let dependentDialects = ["cir::CIRDialect"];
}

def CIRInternalizeIndex : Pass<"cir-internalize-index", "mlir::ModuleOp"> {
  let summary = "Internalizes symbols listed in a cir-lto-index plan";
  let description = [{
    Reads the per-module `internalize` array from a `cir-lto-index` JSON file
    and turns the listed functions and globals into internal symbols (internal
    linkage, private visibility).

    The index only lists hidden symbols with a unique prevailing definition
    that are never referenced from another module and are not address-taken
    outside their defining module, so the rewrite is safe without renaming.
  }];
  let constructor = "mlir::createCIRInternalizeIndexPass()";
  let options = [
    Option<"indexPath", "index", "std::string", /*default=*/"\"\"",
           "Path to the cir-lto-index JSON file">,
    Option<"moduleLabel", "module", "std::string", /*default=*/"\"\"",
           "Module label in the index (for example the summary file stem)">,
    Option<"statsPath", "stats", "std::string", /*default=*/"\"\"",
           "Write internalization statistics to this JSON file">,
  ];
  let dependentDialects = ["cir::CIRDialect"];
}

def HoistAllocas : Pass<"cir-hoist-allocas"> {
  let summary = "Hoist allocas to the entry of the function";
  let description = [{
    This pass hoist all non-dynamic allocas to the entry of the function.
    This is helpful for later code generation.
  }];
  let constructor = "mlir::createHoistAllocasPass()";
  let dependentDialects = ["cir::CIRDialect"];
}

def CIRFlattenCFG : Pass<"cir-flatten-cfg"> {
  let summary = "Produces flatten CFG";
  let description = [{
    This pass transforms CIR by inlining all the nested regions. Thus,
    the following conditions are true after the pass applied:
    - there are no nested regions in any function body
    - all the blocks in a function belong to the parent region
    In other words, this pass removes such CIR operations like IfOp, LoopOp,
    ScopeOp and etc. and produces a flat CIR.
  }];
  let constructor = "mlir::createCIRFlattenCFGPass()";
  let dependentDialects = ["cir::CIRDialect"];
}

def GotoSolver : Pass<"cir-goto-solver", "mlir::ModuleOp"> {
  let summary = "Replaces goto operations with branches";
  let description = [{
    This pass transforms CIR and replaces goto-s with branch
    operations to the proper blocks.
  }];
  let constructor = "mlir::createGotoSolverPass()";
  let dependentDialects = ["cir::CIRDialect"];
}

def CXXABILowering : Pass<"cir-cxxabi-lowering", "mlir::ModuleOp"> {
  let summary = "Lower CIR according to C++ ABI requirements";
  let description = [{
    This pass lowers CIR operations and types that represent high-level C/C++
    constructs to a more fundamental form according to the target ABI
    requirements.

    See the description of the `TargetLowering` pass for the difference between
    this pass and the `TargetLowering` pass.
  }];
  let constructor = "mlir::createCXXABILoweringPass()";
  let dependentDialects = ["cir::CIRDialect"];
}

def TargetLowering : Pass<"cir-target-lowering", "mlir::ModuleOp"> {
  let summary = "Lower CIR to a target-specific form";
  let description = [{
    This pass lowers CIR operations from a target-agnostic form to a
    target-specific form without considering ABI requirements.

    CIR has three passes in its lowering pipeline that transform input CIR
    according to target-specific requirements, scheduled in the pipeline by the
    following order:

      1. The `TargetLowering` pass.
      2. The `CXXABILowering` pass.
      3. The `CallConvLowering` pass.

    The `TargetLowering` pass acts more like a legalization pass. It ensures
    every operation in CIR conforms to the target's constraints. An example
    would be the handling of synchronization scopes of atomic operations. The
    x86 family of targets only support a system-wide synchronization scope, thus
    any atomic operations with a different synchronization scope would be
    transformed to use the system-wide scope in this pass.

    The `CXXABILowering` pass and the `CallConvLowering` pass transform the
    CIR according to the target's ABI requirements. The former handles all
    ABI-related lowering except for calling convention handling, which is
    handled specifically in the latter. Example transformations that the
    `CXXABILowering` pass could make include:

      - Replace C/C++ types that have an ABI-defined layout with more
        fundamental types corresponding to the ABI requirements. For example,
        the layout of the pointer-to-data-member type in C++ is ABI-defined,
        thus the `CXXABILowering` pass would replace all occurrences of this
        type according to the ABI requirements. With a typical target ABI, it
        will be replaced by the `ptrdiff_t` type since this is the type most
        ABIs use for the layout of the pointer-to-data-member type.
      - Replace CIR operations that have ABI-dependent implementations with more
        fundamental operations. For example, the `dynamic_cast` operator in C++
        is implemented in an ABI-dependent way, typically by calling into a
        library function provided by the implementation. The `CXXABILowering`
        pass would thus replace all `cir.dyn_cast` operations with corresponding
        library function calls.

    The `CallConvLowering` pass is dedicated to handle calling conventions. It
    rewrites function signatures according to calling convention requirements,
    and updates function body and call sites accordingly. For example, when
    passing a large struct by value in C/C++, most ABIs require passing a
    pointer to a copy of the struct instead. Thus, the `CallConvLowering` pass
    would rewrite function signatures that take a value of a large struct type
    to take a pointer to the struct type instead, and update the function body
    and the call sites accordingly.
  }];
  let constructor = "mlir::createTargetLoweringPass()";
  let dependentDialects = ["cir::CIRDialect"];
}

def CIREHABILowering : Pass<"cir-eh-abi-lowering", "mlir::ModuleOp"> {
  let summary = "Lower flattened CIR EH operations to target-specific ABI form";
  let description = [{
    This pass lowers the ABI-agnostic exception handling operations produced by
    CFG flattening into an ABI-specific form. Currently only the Itanium C++
    ABI is implemented.

    For the Itanium ABI, the pass performs the following transformations:
      - Replaces `cir.eh.initiate` with `cir.eh.inflight_exception`
      - Replaces `cir.eh.dispatch` with `cir.eh.typeid` + comparison chains
      - Removes `cir.begin_cleanup` and `cir.end_cleanup` operations
      - Replaces `cir.begin_catch` with a call to `__cxa_begin_catch`
      - Replaces `cir.end_catch` with a call to `__cxa_end_catch`
      - Replaces `cir.resume` with `cir.resume.flat`
      - Sets the personality function attribute on functions that require EH

    If a non-Itanium ABI is specified, the pass emits a diagnostic indicating
    that the target is not yet implemented.
  }];
  let constructor = "mlir::createCIREHABILoweringPass()";
  let dependentDialects = ["cir::CIRDialect"];
}

def LoweringPrepare : Pass<"cir-lowering-prepare", "mlir::ModuleOp"> {
  let summary = "Lower to more fine-grained CIR operations before lowering to "
    "other dialects";
  let description = [{
    This pass does preparation work for lowering to other dialects. For example,
    it may expand the global variable initialziation in a more ABI-friendly form.
  }];
  let constructor = "mlir::createLoweringPreparePass()";
  let dependentDialects = ["cir::CIRDialect"];
}

def IdiomRecognizer : Pass<"cir-idiom-recognizer", "mlir::ModuleOp"> {
  let summary = "Raise calls to C/C++ libraries to CIR operations";
  let description = [{
    This pass recognizes idiomatic C++ usage and captures information about C++
    standard library containers, library functions calls, and types into CIR
    operations, attributes and types.
  }];
  let constructor = "mlir::createIdiomRecognizerPass()";
  let dependentDialects = ["cir::CIRDialect"];
}

def LibOpt : Pass<"cir-lib-opt"> {
  let summary = "Optimize C/C++ library calls";
  let description = [{
    This pass applies transformations on C/C++ standard library idioms,
    such as library function calls and structs raised to CIR operations
     using the `cir-idiom-recognize` pass.
  }];

  let constructor = "mlir::createLibOptPass()";
  let dependentDialects = ["cir::CIRDialect"];
}

def CallConvLowering : Pass<"cir-call-conv-lowering", "mlir::ModuleOp"> {
  let summary = "Lower CIR function signatures and call sites to match target ABI";
  let description = [{
    This pass rewrites `cir.func` signatures and `cir.call` sites to match the
    target ABI's calling convention requirements (extension attributes, struct
    coercion, sret/byval indirect passing, struct flattening, etc.).

    Requirements on the input IR:

    - All C++-specific CIR types must already be lowered to ABI-relevant
      shapes.  In particular, member pointers and method types must have
      been rewritten by `CXXABILowering` so that the pass sees only the
      final ABI representation of each value.
    - The module must carry a `dlti.dl_spec` attribute so the classifier
      can query type sizes and alignments.

    Two driver modes select how each function's classification is computed:

    - `target=<name>` selects an ABI target.  The clang pipeline picks the
      target from the module triple.  Supported targets:
      - `"x86_64"`: System V.
      - `"amdgpu"`: AMDGPU.
      - `"spirv"`: SPIR-V (`spirv`, `spirv32`, `spirv64` triples).
      - `"aarch64"`: AAPCS64 and its Darwin variant.
      - `"test"`: the MLIR test target in `mlir/lib/ABI/Targets/Test/`.
      Other targets will be added as the LLVM ABI library ships them.
    - `classification-attr=<name>` reads a `DictionaryAttr` named `<name>`
      from each `cir.func` and parses it via the test-target injection
      helper.  Used by tests to inject arbitrary classifications without
      depending on a real ABI target.

    Exactly one of the two options must be set.
  }];
  let constructor = "mlir::createCallConvLoweringPass()";
  let dependentDialects = ["cir::CIRDialect"];
  let options = [
    Option<"target", "target", "cir::CallConvTarget",
           /*default=*/"cir::CallConvTarget::None",
           "Target whose ABI rules drive classification",
           [{::llvm::cl::values(
             clEnumValN(cir::CallConvTarget::Test, "test",
                        "MLIR test ABI target"),
             clEnumValN(cir::CallConvTarget::X86_64, "x86_64",
                        "x86_64 System V"),
             clEnumValN(cir::CallConvTarget::AMDGPU, "amdgpu",
                        "AMDGPU"),
             clEnumValN(cir::CallConvTarget::SPIRV, "spirv", "SPIR-V"),
             clEnumValN(cir::CallConvTarget::AArch64, "aarch64",
                        "AArch64 AAPCS64")
           )}]>,
    Option<"classificationAttr", "classification-attr", "std::string",
           /*default=*/"\"\"",
           "Function attribute name carrying a pre-built FunctionClassification "
           "DictionaryAttr (alternative to target=, used by tests)">,
    Option<"x86AvxAbiLevel", "x86-avx-abi-level", "llvm::abi::X86AVXABILevel",
           /*default=*/"llvm::abi::X86AVXABILevel::None",
           "AVX ABI level for the x86_64 target",
           [{::llvm::cl::values(
             clEnumValN(llvm::abi::X86AVXABILevel::None, "none", "No AVX"),
             clEnumValN(llvm::abi::X86AVXABILevel::AVX, "avx", "AVX"),
             clEnumValN(llvm::abi::X86AVXABILevel::AVX512, "avx512", "AVX512")
           )}]>,
    Option<"allowsX86TargetAttrAvx", "x86-target-attr-avx", "bool",
           /*default=*/"true",
           "Let a function's own target features raise its AVX ABI level "
           "above x86-avx-abi-level">,
  ];
}

#endif // CLANG_CIR_DIALECT_PASSES_TD
