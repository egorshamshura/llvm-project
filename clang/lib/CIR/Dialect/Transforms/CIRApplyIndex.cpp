//===- CIRApplyIndex.cpp - Apply a CIR LTO index plan --------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// Applies the per-module plan produced by `cir-lto-index` to a CIR module.
//
// Only indirect calls whose target set the index proved exact are rewritten:
//   - one target: the indirect call becomes a direct call;
//   - several targets: a chain of pointer comparisons selects one of several
//     direct calls, with `cir.unreachable` as the final arm.
//
// Calls with inexact or unresolved target sets are left untouched. Callee
// declarations that are not present in the module are materialized from the
// type spelling carried in the index.
//
//===----------------------------------------------------------------------===//

#include "mlir/AsmParser/AsmParser.h"
#include "mlir/IR/Builders.h"
#include "mlir/IR/BuiltinOps.h"
#include "mlir/IR/SymbolTable.h"
#include "mlir/Pass/Pass.h"
#include "clang/CIR/Dialect/IR/CIRDialect.h"
#include "clang/CIR/Dialect/Passes.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/Support/FileSystem.h"
#include "llvm/Support/JSON.h"
#include "llvm/Support/MemoryBuffer.h"
#include "llvm/Support/Path.h"
#include "llvm/Support/raw_ostream.h"

#include <map>
#include <optional>
#include <string>
#include <utility>
#include <vector>

using namespace mlir;
using namespace cir;

namespace json = llvm::json;

namespace mlir {
#define GEN_PASS_DECL
#include "clang/CIR/Dialect/Passes.h.inc"
#define GEN_PASS_DEF_CIRAPPLYINDEX
#include "clang/CIR/Dialect/Passes.h.inc"
} // namespace mlir

namespace {

std::string getString(const json::Object &object, StringRef key,
                      StringRef fallback = "") {
  if (std::optional<StringRef> value = object.getString(key))
    return value->str();
  return fallback.str();
}

unsigned getUInt(const json::Object &object, StringRef key,
                 unsigned fallback = 0) {
  if (std::optional<int64_t> value = object.getInteger(key))
    return static_cast<unsigned>(*value);
  return fallback;
}

bool getBool(const json::Object &object, StringRef key, bool fallback = false) {
  if (std::optional<bool> value = object.getBoolean(key))
    return *value;
  return fallback;
}

/// Match the labels used by the experiment harness: `arith.c`,
/// `arith.cir` and `.../arith.summary.json` all become `arith`.
std::string labelForPath(StringRef path) {
  StringRef base = llvm::sys::path::filename(path);
  for (StringRef suffix : {StringRef(".summary.json"), StringRef(".json"),
                           StringRef(".cir"), StringRef(".c")}) {
    if (base.ends_with(suffix))
      return base.drop_back(suffix.size()).str();
  }
  return base.str();
}

bool isLocalLinkage(StringRef linkage) {
  return linkage == "internal" || linkage == "private" ||
         linkage == "cir_private";
}

struct TargetInfo {
  std::string name;
  std::string module;
  std::string linkage;
  std::string type;
};

struct CallPlan {
  std::string caller;
  unsigned callId = 0;
  bool resolved = false;
  bool targetsExact = false;
  std::vector<TargetInfo> targets;
  // Exact array tables carry the callee for each slot, so a call through
  // `table[index]` can become a switch instead of a pointer-comparison chain.
  std::string orderedGlobal;
  std::vector<std::string> orderedTargets;
  // Speculative virtual-call promotion: guard on the loaded function pointer,
  // call the known target directly, and keep the original indirect call as a
  // fallback when no guard matches.
  bool promotion = false;
  bool fallback = false;
};

struct AppliedCall {
  std::string caller;
  unsigned callId = 0;
  std::string kind;
  std::vector<std::string> targets;
};

struct SkippedCall {
  std::string caller;
  unsigned callId = 0;
  std::string reason;
};

struct ApplyStats {
  unsigned direct = 0;
  unsigned guarded = 0;
  unsigned switches = 0;
  unsigned promotions = 0;
  std::vector<AppliedCall> applied;
  std::vector<SkippedCall> skipped;
};

std::string planKey(StringRef caller, unsigned callId) {
  return (caller + "#" + std::to_string(callId)).str();
}

bool loadPlan(StringRef indexPath, StringRef wantedModule,
              std::map<std::string, CallPlan> &plans, std::string &error) {
  llvm::ErrorOr<std::unique_ptr<llvm::MemoryBuffer>> buffer =
      llvm::MemoryBuffer::getFile(indexPath);
  if (!buffer) {
    error =
        "cannot open '" + indexPath.str() + "': " + buffer.getError().message();
    return false;
  }

  llvm::Expected<json::Value> parsed = json::parse((*buffer)->getBuffer());
  if (!parsed) {
    error = "cannot parse index: " + llvm::toString(parsed.takeError());
    return false;
  }

  const json::Object *root = parsed->getAsObject();
  if (!root) {
    error = "index root is not a JSON object";
    return false;
  }

  const json::Object *wanted = nullptr;
  if (const json::Array *modulePlans = root->getArray("plans")) {
    for (const json::Value &value : *modulePlans) {
      const json::Object *plan = value.getAsObject();
      if (!plan)
        continue;
      if (labelForPath(getString(*plan, "module")) == wantedModule) {
        wanted = plan;
        break;
      }
    }
  }
  if (!wanted) {
    error = "no plan for module '" + wantedModule.str() + "' in the index";
    return false;
  }

  auto parseCall = [&](const json::Object &object, bool resolved) {
    CallPlan plan;
    plan.caller = getString(object, "caller");
    plan.callId = getUInt(object, "call_id");
    plan.resolved = resolved;
    plan.targetsExact = getBool(object, "targets_exact");
    if (const json::Array *targets = object.getArray("targets")) {
      for (const json::Value &value : *targets) {
        const json::Object *target = value.getAsObject();
        if (!target)
          continue;
        TargetInfo info;
        info.name = getString(*target, "name");
        info.module = labelForPath(getString(*target, "module"));
        info.linkage = getString(*target, "linkage", "external");
        info.type = getString(*target, "type");
        plan.targets.push_back(std::move(info));
      }
    }
    plan.orderedGlobal = getString(object, "ordered_global");
    if (const json::Array *ordered = object.getArray("ordered_targets"))
      for (const json::Value &value : *ordered)
        if (std::optional<StringRef> name = value.getAsString())
          plan.orderedTargets.push_back(name->str());
    plan.promotion = getBool(object, "promotion");
    plan.fallback = getBool(object, "fallback");
    if (!plan.caller.empty())
      plans[planKey(plan.caller, plan.callId)] = std::move(plan);
  };

  if (const json::Array *resolved = wanted->getArray("resolved_indirect_calls"))
    for (const json::Value &value : *resolved)
      if (const json::Object *object = value.getAsObject())
        parseCall(*object, /*resolved=*/true);

  if (const json::Array *unresolved =
          wanted->getArray("unresolved_indirect_calls"))
    for (const json::Value &value : *unresolved)
      if (const json::Object *object = value.getAsObject())
        parseCall(*object, /*resolved=*/false);

  // Promotion plans are parsed last so they take precedence over the
  // unresolved entry for the same call site.
  if (const json::Array *promotions = wanted->getArray("promotion_candidates"))
    for (const json::Value &value : *promotions)
      if (const json::Object *object = value.getAsObject())
        parseCall(*object, /*resolved=*/true);

  return true;
}

/// Create the declaration for a target if the module does not already name it.
/// Returns null when the index type cannot be parsed or conflicts with an
/// existing symbol.
cir::FuncOp materializeTarget(ModuleOp module, const TargetInfo &info,
                              cir::FuncType type) {
  if (Operation *symbol = SymbolTable::lookupSymbolIn(module, info.name)) {
    auto function = dyn_cast<cir::FuncOp>(symbol);
    if (!function || function.getFunctionType() != type)
      return {};
    return function;
  }

  OpBuilder builder(module.getBodyRegion());
  builder.setInsertionPointToStart(module.getBody());
  cir::FuncOp function =
      cir::FuncOp::create(builder, module.getLoc(), info.name, type);
  // Declarations carry private visibility by default in CIR; linkage stays
  // external so the later link step can resolve the definition.
  SymbolTable::setSymbolVisibility(function, SymbolTable::Visibility::Private);
  return function;
}

cir::CallOp createDirectCall(OpBuilder &builder, Location loc,
                             cir::CallOp original, cir::FuncOp callee,
                             ValueRange args) {
  MLIRContext *context = builder.getContext();
  Type resultType = original.getNumResults() ? original.getResult().getType()
                                             : cir::VoidType::get(context);
  auto call = cir::CallOp::create(
      builder, loc, SymbolRefAttr::get(context, callee.getSymName()),
      resultType, args);
  call->setAttrs(original->getAttrs());
  call->setAttr("callee", SymbolRefAttr::get(context, callee.getSymName()));
  return call;
}

/// Emit the comparison chain for a multi-target devirtualization. Each arm
/// stores its direct-call result into `slot`; the final arm is unreachable
/// because the target set is exact. `insideRegion` tells the builder whether
/// the current block needs an explicit `cir.yield` after a nested `cir.if`.
void buildDispatchChain(OpBuilder &builder, Location loc, Value indirect,
                        ArrayRef<cir::FuncOp> callees, size_t index,
                        ValueRange args, Value slot, cir::CallOp original,
                        bool insideRegion) {
  if (index >= callees.size()) {
    cir::UnreachableOp::create(builder, loc);
    return;
  }

  cir::FuncOp callee = callees[index];
  auto targetPointer = cir::GetGlobalOp::create(
      builder, loc, indirect.getType(),
      SymbolRefAttr::get(builder.getContext(), callee.getSymName()));
  auto condition = cir::CmpOp::create(builder, loc, cir::CmpOpKind::eq,
                                      indirect, targetPointer);

  cir::IfOp::create(
      builder, loc, condition, /*withElseRegion=*/true,
      [&](OpBuilder &thenBuilder, Location thenLoc) {
        auto direct =
            createDirectCall(thenBuilder, thenLoc, original, callee, args);
        if (slot)
          cir::StoreOp::create(thenBuilder, thenLoc, direct.getResult(), slot);
        cir::YieldOp::create(thenBuilder, thenLoc);
      },
      [&](OpBuilder &elseBuilder, Location elseLoc) {
        buildDispatchChain(elseBuilder, elseLoc, indirect, callees, index + 1,
                           args, slot, original, /*insideRegion=*/true);
      });

  if (insideRegion)
    cir::YieldOp::create(builder, loc);
}

/// Match `load(get_element(get_global(table), index))`: a call through an
/// element of an exact function-pointer array. Returns the table name and the
/// runtime index value.
std::optional<std::pair<std::string, Value>> matchTableIndex(Value target) {
  auto load = target.getDefiningOp<cir::LoadOp>();
  if (!load)
    return std::nullopt;

  Value addr = load.getAddr();
  while (auto cast = addr.getDefiningOp<cir::CastOp>())
    addr = cast.getSrc();
  auto element = addr.getDefiningOp<cir::GetElementOp>();
  if (!element)
    return std::nullopt;

  Value base = element.getBase();
  while (auto cast = base.getDefiningOp<cir::CastOp>())
    base = cast.getSrc();
  auto getGlobal = base.getDefiningOp<cir::GetGlobalOp>();
  if (!getGlobal)
    return std::nullopt;

  return std::make_pair(getGlobal.getName().str(), element.getIndex());
}

/// Replace a call through `table[index]` with a `cir.switch` on the index.
/// Unlike the pointer-comparison chain this preserves the dense dispatch shape,
/// so the target backend can lower it to a jump table and inline the arms.
void buildTableSwitch(OpBuilder &builder, Location loc, cir::CallOp original,
                      Value index, ArrayRef<cir::FuncOp> orderedCallees,
                      ValueRange args, Value slot) {
  cir::SwitchOp::create(
      builder, loc, index,
      [&](OpBuilder &caseBuilder, Location caseLoc, OperationState &) {
        Block *switchBlock = caseBuilder.getBlock();
        for (size_t i = 0; i < orderedCallees.size(); ++i) {
          Attribute caseValue =
              cir::IntAttr::get(index.getType(), static_cast<int64_t>(i));
          ArrayAttr cases = caseBuilder.getArrayAttr({caseValue});
          OpBuilder::InsertPoint insertPoint;
          cir::CaseOp::create(caseBuilder, caseLoc, cases,
                              cir::CaseOpKind::Equal, insertPoint);
          caseBuilder.restoreInsertionPoint(insertPoint);
          auto direct = createDirectCall(caseBuilder, caseLoc, original,
                                         orderedCallees[i], args);
          if (slot)
            cir::StoreOp::create(caseBuilder, caseLoc, direct.getResult(),
                                 slot);
          cir::BreakOp::create(caseBuilder, caseLoc);
          caseBuilder.setInsertionPointToEnd(switchBlock);
        }
        cir::YieldOp::create(caseBuilder, caseLoc);
      });
}

/// A virtual method expects a pointer to its own class as `this`; the caller
/// has a pointer to the base class. The address is unchanged, so a pointer
/// bitcast is enough.
llvm::SmallVector<Value, 8> adjustVirtualArgs(OpBuilder &builder, Location loc,
                                              ValueRange args,
                                              cir::FuncOp callee) {
  llvm::SmallVector<Value, 8> adjusted(args.begin(), args.end());
  ArrayRef<Type> inputs = callee.getFunctionType().getInputs();
  if (adjusted.empty() || inputs.empty() || adjusted[0].getType() == inputs[0])
    return adjusted;
  if (!isa<cir::PointerType>(adjusted[0].getType()) ||
      !isa<cir::PointerType>(inputs[0]))
    return adjusted;
  adjusted[0] = cir::CastOp::create(builder, loc, inputs[0],
                                    cir::CastKind::bitcast, adjusted[0]);
  return adjusted;
}

/// Guarded speculative promotion: compare the loaded virtual function pointer
/// with each known target, call the target directly on a match, and keep the
/// original indirect call as the final fallback.
void buildPromotionChain(OpBuilder &builder, Location loc, Value indirect,
                         ArrayRef<cir::FuncOp> callees, size_t index,
                         ValueRange args, Value slot, cir::CallOp original,
                         bool insideRegion) {
  Type resultType = original.getNumResults()
                        ? original.getResult().getType()
                        : cir::VoidType::get(builder.getContext());
  if (index >= callees.size()) {
    llvm::SmallVector<Value, 8> operands;
    operands.push_back(indirect);
    operands.append(args.begin(), args.end());
    auto fallback = cir::CallOp::create(builder, loc, SymbolRefAttr(),
                                        resultType, operands);
    fallback->setAttrs(original->getAttrs());
    if (original->getAttr("callee"))
      fallback->removeAttr("callee");
    fallback->setAttr("cir.promotion_fallback",
                      UnitAttr::get(builder.getContext()));
    if (slot)
      cir::StoreOp::create(builder, loc, fallback.getResult(), slot);
    cir::YieldOp::create(builder, loc);
    return;
  }

  cir::FuncOp callee = callees[index];
  Value targetPointer = cir::GetGlobalOp::create(
      builder, loc, cir::PointerType::get(callee.getFunctionType()),
      SymbolRefAttr::get(builder.getContext(), callee.getSymName()));
  if (targetPointer.getType() != indirect.getType())
    targetPointer = cir::CastOp::create(builder, loc, indirect.getType(),
                                        cir::CastKind::bitcast, targetPointer);
  auto condition = cir::CmpOp::create(builder, loc, cir::CmpOpKind::eq,
                                      indirect, targetPointer);
  cir::IfOp::create(
      builder, loc, condition, /*withElseRegion=*/true,
      [&](OpBuilder &thenBuilder, Location thenLoc) {
        llvm::SmallVector<Value, 8> adjusted =
            adjustVirtualArgs(thenBuilder, thenLoc, args, callee);
        auto direct =
            createDirectCall(thenBuilder, thenLoc, original, callee, adjusted);
        if (slot)
          cir::StoreOp::create(thenBuilder, thenLoc, direct.getResult(), slot);
        cir::YieldOp::create(thenBuilder, thenLoc);
      },
      [&](OpBuilder &elseBuilder, Location elseLoc) {
        buildPromotionChain(elseBuilder, elseLoc, indirect, callees, index + 1,
                            args, slot, original, /*insideRegion=*/true);
      });

  if (insideRegion)
    cir::YieldOp::create(builder, loc);
}

void writeStats(StringRef statsPath, StringRef moduleLabel,
                const ApplyStats &stats) {
  std::string text;
  llvm::raw_string_ostream os(text);
  json::OStream j(os, 2);
  j.object([&] {
    j.attribute("schema", "cir-apply-index");
    j.attribute("schema_version", 1);
    j.attribute("module", moduleLabel);
    j.attributeArray("transformed", [&] {
      for (const AppliedCall &call : stats.applied) {
        j.object([&] {
          j.attribute("caller", call.caller);
          j.attribute("call_id", call.callId);
          j.attribute("kind", call.kind);
          j.attributeArray("targets", [&] {
            for (const std::string &target : call.targets)
              j.value(target);
          });
        });
      }
    });
    j.attributeArray("skipped", [&] {
      for (const SkippedCall &call : stats.skipped) {
        j.object([&] {
          j.attribute("caller", call.caller);
          j.attribute("call_id", call.callId);
          j.attribute("reason", call.reason);
        });
      }
    });
    j.attributeObject("counts", [&] {
      j.attribute("direct", stats.direct);
      j.attribute("guarded", stats.guarded);
      j.attribute("switch", stats.switches);
      j.attribute("promoted", stats.promotions);
      j.attribute("skipped", static_cast<uint64_t>(stats.skipped.size()));
    });
  });
  os.flush();

  std::error_code ec;
  llvm::raw_fd_ostream file(statsPath, ec, llvm::sys::fs::OF_Text);
  if (ec)
    llvm::errs() << "cir-apply-index: cannot open '" << statsPath
                 << "': " << ec.message() << "\n";
  else
    file << text << '\n';
}

struct CIRApplyIndexPass : public impl::CIRApplyIndexBase<CIRApplyIndexPass> {
  void runOnOperation() override;
};

} // namespace

void CIRApplyIndexPass::runOnOperation() {
  ModuleOp module = getOperation();
  StringRef indexFile = indexPath.getValue();
  StringRef wantedModule = moduleLabel.getValue();
  if (indexFile.empty() || wantedModule.empty()) {
    module.emitError("cir-apply-index requires both 'index' and 'module'");
    signalPassFailure();
    return;
  }

  std::map<std::string, CallPlan> plans;
  std::string error;
  if (!loadPlan(indexFile, wantedModule, plans, error)) {
    module.emitError("cir-apply-index: ") << error;
    signalPassFailure();
    return;
  }

  // Collect first: materializing callee declarations appends to the module
  // body and would invalidate a walk that is still in progress.
  struct PendingCall {
    cir::CallOp call;
    CallPlan plan;
  };
  llvm::SmallVector<PendingCall, 16> pending;
  for (cir::FuncOp function : module.getOps<cir::FuncOp>()) {
    if (function.isDeclaration())
      continue;
    unsigned callId = 0;
    function.walk([&](cir::CallOp call) {
      if (!call.isIndirect())
        return;
      ++callId;
      auto it = plans.find(planKey(function.getSymName(), callId));
      if (it != plans.end())
        pending.push_back({call, it->second});
    });
  }

  ApplyStats stats;
  for (PendingCall &item : pending) {
    cir::CallOp call = item.call;
    const CallPlan &plan = item.plan;

    if (!plan.resolved && !plan.promotion) {
      stats.skipped.push_back({plan.caller, plan.callId, "unresolved"});
      continue;
    }
    if (!plan.promotion && (!plan.targetsExact || plan.targets.empty())) {
      stats.skipped.push_back({plan.caller, plan.callId, "not_exact"});
      continue;
    }
    if (plan.targets.empty()) {
      stats.skipped.push_back({plan.caller, plan.callId, "missing_target"});
      continue;
    }
    // A multi-target devirtualization pays off only when the selected arms can
    // be inlined; otherwise the extra compare/jump-table dispatch costs more
    // than the original indirect call. The experiment pipeline sets this to 1
    // for devirt-only runs and leaves it unlimited when import is enabled.
    if (maxGuardedTargets > 0 && plan.targets.size() > maxGuardedTargets) {
      stats.skipped.push_back({plan.caller, plan.callId, "target_limit"});
      continue;
    }

    // Resolve and validate every target before touching the IR.
    llvm::SmallVector<cir::FuncOp, 4> callees;
    std::string reason;
    for (const TargetInfo &target : plan.targets) {
      if (target.name.empty() || target.type.empty()) {
        reason = "missing_target";
        break;
      }
      if (isLocalLinkage(target.linkage) && target.module != wantedModule) {
        reason = "local_target";
        break;
      }
      Type parsed = mlir::parseType(target.type, module.getContext());
      auto functionType = dyn_cast_or_null<cir::FuncType>(parsed);
      if (!functionType) {
        reason = "missing_target";
        break;
      }
      cir::FuncOp callee = materializeTarget(module, target, functionType);
      if (!callee) {
        reason = "missing_target";
        break;
      }
      callees.push_back(callee);
    }
    if (!reason.empty()) {
      stats.skipped.push_back({plan.caller, plan.callId, reason});
      continue;
    }

    // A call through an exact function-pointer array can keep its dense
    // dispatch shape: switch on the array index and call the slot's target.
    bool useTableSwitch = false;
    Value tableIndex;
    llvm::SmallVector<cir::FuncOp, 8> orderedCallees;
    if (callees.size() > 1 && !plan.orderedTargets.empty()) {
      std::map<std::string, cir::FuncOp> calleeByName;
      for (size_t i = 0; i < plan.targets.size(); ++i)
        calleeByName[plan.targets[i].name] = callees[i];

      bool complete = true;
      for (const std::string &name : plan.orderedTargets) {
        auto it = calleeByName.find(name);
        if (it == calleeByName.end()) {
          complete = false;
          break;
        }
        orderedCallees.push_back(it->second);
      }
      // The ordered list must cover every unique target as well, otherwise a
      // slot is missing from the switch.
      for (const TargetInfo &target : plan.targets) {
        bool present = false;
        for (const std::string &name : plan.orderedTargets)
          if (name == target.name) {
            present = true;
            break;
          }
        if (!present) {
          complete = false;
          break;
        }
      }

      if (complete) {
        std::optional<std::pair<std::string, Value>> match =
            matchTableIndex(call.getIndirectCall());
        if (match && match->first == plan.orderedGlobal &&
            isa<cir::IntType>(match->second.getType())) {
          useTableSwitch = true;
          tableIndex = match->second;
        }
      }
    }

    AppliedCall applied;
    applied.caller = plan.caller;
    applied.callId = plan.callId;
    if (plan.promotion)
      applied.kind = "promoted";
    else
      applied.kind = callees.size() == 1
                         ? "direct"
                         : (useTableSwitch ? "switch" : "guarded");
    for (const TargetInfo &target : plan.targets)
      applied.targets.push_back(target.name);
    stats.applied.push_back(std::move(applied));

    if (plan.promotion) {
      OpBuilder builder(call);
      Value resultSlot;
      Type resultType;
      if (call.getNumResults()) {
        resultType = call.getResult().getType();
        auto alloca = cir::AllocaOp::create(
            builder, call.getLoc(), cir::PointerType::get(resultType),
            "cir.promote.result", builder.getI64IntegerAttr(8));
        resultSlot = alloca.getAddr();
      }
      buildPromotionChain(builder, call.getLoc(), call.getIndirectCall(),
                          callees, /*index=*/0, call.getArgOperands(),
                          resultSlot, call, /*insideRegion=*/false);
      if (resultSlot) {
        auto loaded =
            cir::LoadOp::create(builder, call.getLoc(), resultType, resultSlot);
        call.getResult().replaceAllUsesWith(loaded.getResult());
      }
      call.erase();
      ++stats.promotions;
      continue;
    }

    if (callees.size() == 1) {
      OpBuilder builder(call);
      auto direct = createDirectCall(builder, call.getLoc(), call, callees[0],
                                     call.getArgOperands());
      if (call.getNumResults())
        call.getResult().replaceAllUsesWith(direct.getResult());
      call.erase();
      ++stats.direct;
      continue;
    }

    OpBuilder builder(call);
    Value resultSlot;
    Type resultType;
    if (call.getNumResults()) {
      resultType = call.getResult().getType();
      auto alloca = cir::AllocaOp::create(
          builder, call.getLoc(), cir::PointerType::get(resultType),
          "cir.devirt.result", builder.getI64IntegerAttr(8));
      resultSlot = alloca.getAddr();
    }

    if (useTableSwitch) {
      buildTableSwitch(builder, call.getLoc(), call, tableIndex, orderedCallees,
                       call.getArgOperands(), resultSlot);
    } else {
      buildDispatchChain(builder, call.getLoc(), call.getIndirectCall(),
                         callees, /*index=*/0, call.getArgOperands(),
                         resultSlot, call, /*insideRegion=*/false);
    }

    if (resultSlot) {
      auto loaded =
          cir::LoadOp::create(builder, call.getLoc(), resultType, resultSlot);
      call.getResult().replaceAllUsesWith(loaded.getResult());
    }
    call.erase();
    if (useTableSwitch)
      ++stats.switches;
    else
      ++stats.guarded;
  }

  StringRef statsFile = statsPath.getValue();
  if (!statsFile.empty())
    writeStats(statsFile, wantedModule, stats);
}

std::unique_ptr<Pass> mlir::createCIRApplyIndexPass() {
  return std::make_unique<CIRApplyIndexPass>();
}
