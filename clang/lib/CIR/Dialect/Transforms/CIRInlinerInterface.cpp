//===- CIRInlinerInterface.cpp - CIR inliner extension --------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "clang/CIR/Dialect/Transforms/CIRInlinerInterface.h"
#include "clang/CIR/Dialect/IR/CIRDialect.h"
#include "mlir/IR/Builders.h"
#include "mlir/IR/DialectRegistry.h"
#include "mlir/IR/IRMapping.h"
#include "mlir/Transforms/InliningUtils.h"
#include "llvm/ADT/STLExtras.h"

#include <optional>

using namespace mlir;
using namespace cir;

namespace {

struct CIRInlinerInterface : public DialectInlinerInterface {
  using DialectInlinerInterface::DialectInlinerInterface;

  bool isLegalToInline(Operation *call, Operation *callable,
                       bool /*wouldBeCloned*/) const final {
    auto callOp = dyn_cast<cir::CallOp>(call);
    auto function = dyn_cast<cir::FuncOp>(callable);
    if (!callOp || !function)
      return false;

    if (std::optional<cir::InlineKind> kind = callOp.getInlineKind())
      if (*kind == cir::InlineKind::NoInline)
        return false;
    if (std::optional<cir::InlineKind> kind = function.getInlineKind())
      if (*kind == cir::InlineKind::NoInline)
        return false;

    // va_start/va_arg cannot move into a non-vararg caller, and the generic
    // inliner does not reconstruct EH regions. Keep both callable classes
    // out of inlining until the ABI-lowering and inliner support exist.
    if (function.getFunctionType().isVarArg())
      return false;
    bool hasUnsupportedControlFlow = false;
    function.walk([&](Operation *operation) {
      StringRef name = operation->getName().getStringRef();
      if (name.starts_with("cir.va_") || name.starts_with("cir.try") ||
          name.starts_with("cir.throw") || name.starts_with("cir.resume") ||
          name.starts_with("cir.eh.") ||
          name.starts_with("cir.begin_catch") ||
          name.starts_with("cir.end_catch") ||
          name.starts_with("cir.catch_param") ||
          name.starts_with("cir.init_catch") ||
          name.starts_with("cir.construct_catch_param") ||
          name.starts_with("cir.begin_cleanup") ||
          name.starts_with("cir.end_cleanup"))
        hasUnsupportedControlFlow = true;
    });
    if (hasUnsupportedControlFlow)
      return false;
    return true;
  }

  bool isLegalToInline(Operation *, Region *, bool, IRMapping &) const final {
    return true;
  }

  bool isLegalToInline(Region *, Region *, bool, IRMapping &) const final {
    return true;
  }

  void handleTerminator(Operation *op, Block *newDest) const final {
    auto returnOp = dyn_cast<cir::ReturnOp>(op);
    if (!returnOp)
      return;
    OpBuilder builder(op);
    cir::BrOp::create(builder, op->getLoc(), newDest, returnOp.getInput());
    op->erase();
  }

  void handleTerminator(Operation *op, ValueRange valuesToRepl) const final {
    auto returnOp = dyn_cast<cir::ReturnOp>(op);
    if (!returnOp)
      return;
    assert(returnOp.getInput().size() == valuesToRepl.size() &&
           "mismatched return arity during inlining");
    for (auto [replacement, value] :
         llvm::zip(valuesToRepl, returnOp.getInput()))
      replacement.replaceAllUsesWith(value);
  }
};

} // namespace

void cir::registerCIRInlinerInterface(mlir::DialectRegistry &registry) {
  registry.addExtension(+[](MLIRContext *, cir::CIRDialect *dialect) {
    dialect->addInterfaces<CIRInlinerInterface>();
  });
}
