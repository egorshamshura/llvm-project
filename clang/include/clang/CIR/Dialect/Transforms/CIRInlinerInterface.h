//===- CIRInlinerInterface.h - CIR inliner extension ------------*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// Registers the CIR implementation of mlir::DialectInlinerInterface. The
// generic MLIR inliner (`--inline`) only knows how to inline callables whose
// dialect provides this interface.
//
//===----------------------------------------------------------------------===//

#ifndef CLANG_CIR_DIALECT_TRANSFORMS_CIRINLINERINTERFACE_H
#define CLANG_CIR_DIALECT_TRANSFORMS_CIRINLINERINTERFACE_H

namespace mlir {
class DialectRegistry;
} // namespace mlir

namespace cir {

/// Add the CIR inliner interface to `registry`. Must be called before the
/// context loads the CIR dialect.
void registerCIRInlinerInterface(mlir::DialectRegistry &registry);

} // namespace cir

#endif // CLANG_CIR_DIALECT_TRANSFORMS_CIRINLINERINTERFACE_H
