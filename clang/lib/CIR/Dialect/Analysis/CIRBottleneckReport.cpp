//===- CIRBottleneckReport.cpp - Report CIR optimization bottlenecks ----===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// This pass scans a CIR module and reports, per function, where optimization
// is currently blocked or where CIR's high-level information is not yet
// exploited. The report is JSON so that it can feed an agent or a later
// cross-module summary/index pass (the ThinLTO-like part of the pipeline).
//
//===----------------------------------------------------------------------===//

#include "mlir/IR/BuiltinOps.h"
#include "mlir/IR/SymbolTable.h"
#include "mlir/Pass/Pass.h"
#include "clang/CIR/Dialect/Analysis/CIRPointsToAnalysis.h"
#include "clang/CIR/Dialect/IR/CIRDialect.h"
#include "clang/CIR/Dialect/Passes.h"
#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/Support/FileSystem.h"
#include "llvm/Support/JSON.h"
#include "llvm/Support/raw_ostream.h"

#include <algorithm>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>

using namespace mlir;
using namespace cir;

namespace mlir {
#define GEN_PASS_DECL
#include "clang/CIR/Dialect/Passes.h.inc"
#define GEN_PASS_DEF_CIRBOTTLENECKREPORT
#include "clang/CIR/Dialect/Passes.h.inc"
} // namespace mlir

namespace {

struct FunctionReport {
  std::string name;
  std::string loc;

  unsigned ops = 0;
  unsigned loops = 0;
  unsigned ifs = 0;
  unsigned allocas = 0;
  unsigned loads = 0;
  unsigned stores = 0;
  unsigned ptrStrides = 0;
  unsigned memberAccesses = 0;
  unsigned elementAccesses = 0;

  unsigned directCalls = 0;
  unsigned indirectCalls = 0;
  unsigned resolvedIndirectCalls = 0;
  unsigned unresolvedIndirectCalls = 0;
  unsigned externalCalls = 0;

  unsigned ptsLoads = 0;
  unsigned ptsUnknown = 0;
  unsigned ptsConcrete = 0;
  bool analysisLimit = false;

  double score = 0.0;
  llvm::SmallVector<std::string, 4> bottlenecks;
  llvm::SmallVector<std::string, 4> indirectTargets;
};

std::string locationString(Location loc) {
  std::string text;
  llvm::raw_string_ostream os(text);
  loc.print(os);
  os.flush();
  return text;
}

std::string moduleName(ModuleOp module) {
  if (std::optional<StringRef> name = module.getSymName())
    return name->str();
  return "<anonymous>";
}

llvm::StringRef severity(double score) {
  if (score >= 8.0)
    return "high";
  if (score >= 4.0)
    return "medium";
  if (score > 0.0)
    return "low";
  return "none";
}

void addUniqueTarget(FunctionReport &report, StringRef name) {
  for (const std::string &existing : report.indirectTargets)
    if (existing == name)
      return;
  report.indirectTargets.push_back(name.str());
}

/// Walk an address expression back to the `cir.get_global` it is based on.
/// Struct-member tables load through `get_element(get_member(@table))`.
cir::GetGlobalOp getGlobalBase(Value value) {
  llvm::SmallPtrSet<Value, 8> visited;
  while (value && visited.insert(value).second) {
    if (auto getGlobal = value.getDefiningOp<cir::GetGlobalOp>())
      return getGlobal;
    if (auto member = value.getDefiningOp<cir::GetMemberOp>()) {
      value = member.getAddr();
      continue;
    }
    if (auto element = value.getDefiningOp<cir::GetElementOp>()) {
      value = element.getBase();
      continue;
    }
    if (auto cast = value.getDefiningOp<cir::CastOp>()) {
      value = cast.getSrc();
      continue;
    }
    if (auto stride = value.getDefiningOp<cir::PtrStrideOp>()) {
      value = stride.getBase();
      continue;
    }
    return {};
  }
  return {};
}

/// Collect function targets from a global initializer, including function
/// pointer arrays nested in records (struct-member dispatch tables).
void collectGlobalViewTargets(Attribute attr, ModuleOp module,
                              llvm::SmallPtrSetImpl<Operation *> &targets) {
  if (!attr)
    return;
  if (auto view = dyn_cast<cir::GlobalViewAttr>(attr)) {
    if (Operation *symbol =
            SymbolTable::lookupSymbolIn(module, view.getSymbol()))
      if (auto fn = dyn_cast<cir::FuncOp>(symbol))
        targets.insert(fn);
    return;
  }
  if (auto array = dyn_cast<ArrayAttr>(attr)) {
    for (Attribute element : array)
      collectGlobalViewTargets(element, module, targets);
    return;
  }
  if (auto array = dyn_cast<cir::ConstArrayAttr>(attr)) {
    collectGlobalViewTargets(array.getElts(), module, targets);
    return;
  }
  if (auto record = dyn_cast<cir::ConstRecordAttr>(attr)) {
    for (Attribute member : record.getMembers())
      collectGlobalViewTargets(member, module, targets);
    return;
  }
  if (auto vector = dyn_cast<cir::ConstVectorAttr>(attr)) {
    for (Attribute element : vector.getElts())
      collectGlobalViewTargets(element, module, targets);
  }
}

/// Resolve a function-pointer value to the functions it may target.
///
/// This deliberately only models the shapes CIRGen currently emits for C
/// function pointers and tables:
///   - `cir.get_global @f` for the address of a function;
///   - `cir.load` from `cir.get_element` of a `cir.global` whose initializer is
///     a `#cir.const_array` of `#cir.global_view<@f>` entries;
///   - `cir.load` from a local `cir.alloca` slot, following stores into it;
///   - pointer casts.
/// Anything else is left unresolved instead of guessed.
void resolveFunctionPointer(Value value, ModuleOp module, cir::FuncOp func,
                            llvm::SmallPtrSetImpl<Operation *> &targets,
                            llvm::SmallPtrSetImpl<Value> &visited,
                            unsigned depth) {
  if (!value || depth > 8 || !visited.insert(value).second)
    return;

  if (auto getGlobal = value.getDefiningOp<cir::GetGlobalOp>()) {
    if (Operation *symbol =
            SymbolTable::lookupSymbolIn(module, getGlobal.getName()))
      if (auto fn = dyn_cast<cir::FuncOp>(symbol))
        targets.insert(fn);
    return;
  }

  if (auto cast = value.getDefiningOp<cir::CastOp>()) {
    resolveFunctionPointer(cast.getSrc(), module, func, targets, visited,
                           depth + 1);
    return;
  }

  auto load = value.getDefiningOp<cir::LoadOp>();
  if (!load)
    return;
  Value addr = load.getAddr();

  if (cir::GetGlobalOp getGlobal = getGlobalBase(addr)) {
    Operation *symbol =
        SymbolTable::lookupSymbolIn(module, getGlobal.getName());
    auto global = dyn_cast_or_null<cir::GlobalOp>(symbol);
    if (!global)
      return;
    std::optional<Attribute> initial = global.getInitialValue();
    if (!initial)
      return;
    collectGlobalViewTargets(*initial, module, targets);
    return;
  }

  if (addr.getDefiningOp<cir::AllocaOp>()) {
    func.walk([&](cir::StoreOp store) {
      if (store.getAddr() == addr)
        resolveFunctionPointer(store.getValue(), module, func, targets, visited,
                               depth + 1);
    });
  }
}

FunctionReport analyzeFunction(cir::FuncOp func, ModuleOp module,
                               unsigned maxFunctionOps,
                               unsigned largeFunctionOps) {
  FunctionReport report;
  report.name = func.getSymName().str();
  report.loc = locationString(func.getLoc());

  llvm::SmallVector<cir::LoadOp, 16> pointerLoads;

  func.walk([&](Operation *op) {
    ++report.ops;

    if (isa<cir::ForOp, cir::WhileOp, cir::DoWhileOp>(op))
      ++report.loops;
    if (isa<cir::IfOp>(op))
      ++report.ifs;
    if (isa<cir::AllocaOp>(op))
      ++report.allocas;
    if (isa<cir::PtrStrideOp>(op))
      ++report.ptrStrides;
    if (isa<cir::GetMemberOp>(op))
      ++report.memberAccesses;
    if (isa<cir::GetElementOp>(op))
      ++report.elementAccesses;

    if (auto load = dyn_cast<cir::LoadOp>(op)) {
      ++report.loads;
      if (isa<cir::PointerType>(load.getResult().getType()))
        pointerLoads.push_back(load);
    }
    if (isa<cir::StoreOp>(op))
      ++report.stores;

    auto call = dyn_cast<cir::CallOp>(op);
    if (!call)
      return;

    if (call.isIndirect()) {
      ++report.indirectCalls;
      llvm::SmallPtrSet<Operation *, 4> targets;
      llvm::SmallPtrSet<Value, 8> visited;
      resolveFunctionPointer(call.getIndirectCall(), module, func, targets,
                             visited, 0);
      if (targets.empty()) {
        ++report.unresolvedIndirectCalls;
      } else {
        ++report.resolvedIndirectCalls;
        llvm::SmallVector<StringRef, 4> names;
        for (Operation *target : targets)
          if (auto fn = dyn_cast<cir::FuncOp>(target))
            names.push_back(fn.getSymName());
        llvm::sort(names);
        for (StringRef name : names)
          addUniqueTarget(report, name);
      }
      return;
    }

    ++report.directCalls;
    std::optional<StringRef> callee = call.getCallee();
    if (!callee)
      return;
    Operation *symbol = SymbolTable::lookupSymbolIn(module, *callee);
    auto fn = dyn_cast_or_null<cir::FuncOp>(symbol);
    if (!fn || fn.isDeclaration())
      ++report.externalCalls;
  });

  if (report.ops > maxFunctionOps) {
    report.analysisLimit = true;
  } else {
    PointsToLimits limits;
    limits.maxOperations = maxFunctionOps;
    PointsToAnalysis pointsTo(func.getOperation(), limits);
    for (cir::LoadOp load : pointerLoads) {
      ++report.ptsLoads;
      if (pointsTo.getPointsTo(load.getResult()).containsUnknown())
        ++report.ptsUnknown;
      else
        ++report.ptsConcrete;
    }
  }

  if (report.analysisLimit)
    report.bottlenecks.push_back("analysis_limit");
  if (report.ptsLoads > 0 && report.ptsUnknown * 2 >= report.ptsLoads)
    report.bottlenecks.push_back("points_to_unknown");
  if (report.unresolvedIndirectCalls > 0)
    report.bottlenecks.push_back("unresolved_indirect_call");
  if (report.externalCalls > 0)
    report.bottlenecks.push_back("external_calls");
  if (report.ops >= largeFunctionOps)
    report.bottlenecks.push_back("large_function");

  if (report.analysisLimit)
    report.score += 10.0;
  report.score += 5.0 * report.unresolvedIndirectCalls;
  if (report.ptsLoads > 0)
    report.score +=
        4.0 * static_cast<double>(report.ptsUnknown) / report.ptsLoads;
  report.score += std::min(3.0, 0.1 * report.externalCalls);
  if (report.ops >= largeFunctionOps)
    report.score += 2.0;

  return report;
}

struct CIRBottleneckReportPass
    : public impl::CIRBottleneckReportBase<CIRBottleneckReportPass> {
  void runOnOperation() override;
};

} // namespace

void CIRBottleneckReportPass::runOnOperation() {
  ModuleOp module = getOperation();

  llvm::SmallVector<FunctionReport, 0> reports;
  for (cir::FuncOp func : module.getOps<cir::FuncOp>()) {
    if (func.isDeclaration())
      continue;
    reports.push_back(analyzeFunction(func, module, maxFunctionOps.getValue(),
                                      largeFunctionOps.getValue()));
  }

  llvm::sort(reports, [](const FunctionReport &a, const FunctionReport &b) {
    return a.score > b.score;
  });

  unsigned functionsWithBottlenecks = 0;
  unsigned analysisLimited = 0;
  unsigned totalIndirect = 0;
  unsigned totalUnresolved = 0;
  unsigned totalExternal = 0;
  unsigned totalPtsLoads = 0;
  unsigned totalPtsUnknown = 0;
  unsigned totalPtsConcrete = 0;
  double totalScore = 0.0;
  for (const FunctionReport &report : reports) {
    if (!report.bottlenecks.empty())
      ++functionsWithBottlenecks;
    if (report.analysisLimit)
      ++analysisLimited;
    totalIndirect += report.indirectCalls;
    totalUnresolved += report.unresolvedIndirectCalls;
    totalExternal += report.externalCalls;
    totalPtsLoads += report.ptsLoads;
    totalPtsUnknown += report.ptsUnknown;
    totalPtsConcrete += report.ptsConcrete;
    totalScore += report.score;
  }

  std::string json;
  llvm::raw_string_ostream os(json);
  llvm::json::OStream j(os, 2);
  j.object([&] {
    j.attribute("module", moduleName(module));
    j.attributeObject("summary", [&] {
      j.attribute("defined_functions", static_cast<uint64_t>(reports.size()));
      j.attribute("functions_with_bottlenecks", functionsWithBottlenecks);
      j.attribute("analysis_limited_functions", analysisLimited);
      j.attribute("indirect_calls", totalIndirect);
      j.attribute("unresolved_indirect_calls", totalUnresolved);
      j.attribute("external_calls", totalExternal);
      j.attribute("points_to_loads", totalPtsLoads);
      j.attribute("points_to_unknown", totalPtsUnknown);
      j.attribute("points_to_concrete", totalPtsConcrete);
      j.attribute("total_score", totalScore);
    });
    j.attributeArray("functions", [&] {
      for (const FunctionReport &report : reports) {
        j.object([&] {
          j.attribute("name", report.name);
          j.attribute("loc", report.loc);
          j.attribute("severity", severity(report.score));
          j.attribute("score", report.score);
          j.attribute("ops", report.ops);
          j.attribute("loops", report.loops);
          j.attribute("ifs", report.ifs);
          j.attribute("allocas", report.allocas);
          j.attribute("loads", report.loads);
          j.attribute("stores", report.stores);
          j.attribute("ptr_strides", report.ptrStrides);
          j.attribute("member_accesses", report.memberAccesses);
          j.attribute("element_accesses", report.elementAccesses);
          j.attribute("direct_calls", report.directCalls);
          j.attribute("indirect_calls", report.indirectCalls);
          j.attribute("resolved_indirect_calls", report.resolvedIndirectCalls);
          j.attribute("unresolved_indirect_calls",
                      report.unresolvedIndirectCalls);
          j.attribute("external_calls", report.externalCalls);
          j.attribute("points_to_loads", report.ptsLoads);
          j.attribute("points_to_unknown", report.ptsUnknown);
          j.attribute("points_to_concrete", report.ptsConcrete);
          j.attribute("analysis_limit", report.analysisLimit);
          j.attributeArray("bottlenecks", [&] {
            for (const std::string &bottleneck : report.bottlenecks)
              j.value(bottleneck);
          });
          j.attributeArray("indirect_targets", [&] {
            for (const std::string &target : report.indirectTargets)
              j.value(target);
          });
        });
      }
    });
  });
  os.flush();

  if (output.getValue().empty()) {
    llvm::outs() << json << '\n';
    return;
  }

  std::error_code ec;
  llvm::raw_fd_ostream file(output.getValue(), ec, llvm::sys::fs::OF_Text);
  if (ec) {
    module.emitError() << "cannot open '" << output.getValue()
                       << "': " << ec.message();
    signalPassFailure();
    return;
  }
  file << json << '\n';
}

std::unique_ptr<Pass> mlir::createCIRBottleneckReportPass() {
  return std::make_unique<CIRBottleneckReportPass>();
}
