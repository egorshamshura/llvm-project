//===- CIRInternalizeIndex.cpp - Internalize indexed symbols -------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// Applies the `internalize` plan produced by `cir-lto-index`.
//
// The index only lists hidden symbols with a unique prevailing definition
// that are not referenced from another module and are not address-taken
// outside their defining module, so no cross-module reference has to be
// rewritten: changing the linkage to internal and the visibility to private
// is enough.
//
//===----------------------------------------------------------------------===//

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

#include <optional>
#include <string>
#include <vector>

using namespace mlir;
using namespace cir;

namespace json = llvm::json;

namespace mlir {
#define GEN_PASS_DECL
#include "clang/CIR/Dialect/Passes.h.inc"
#define GEN_PASS_DEF_CIRINTERNALIZEINDEX
#include "clang/CIR/Dialect/Passes.h.inc"
} // namespace mlir

namespace {

std::string getString(const json::Object &object, StringRef key,
                      StringRef fallback = "") {
  if (std::optional<StringRef> value = object.getString(key))
    return value->str();
  return fallback.str();
}

std::string labelForPath(StringRef path) {
  StringRef base = llvm::sys::path::filename(path);
  for (StringRef suffix :
       {StringRef(".summary.json"), StringRef(".json"), StringRef(".cir"),
        StringRef(".c")}) {
    if (base.ends_with(suffix))
      return base.drop_back(suffix.size()).str();
  }
  return base.str();
}

struct Candidate {
  std::string name;
  std::string kind;
};

struct Internalized {
  std::string name;
  std::string kind;
};

struct Skipped {
  std::string name;
  std::string reason;
};

bool loadPlan(StringRef indexPath, StringRef wantedModule,
              std::vector<Candidate> &candidates, std::string &error) {
  llvm::ErrorOr<std::unique_ptr<llvm::MemoryBuffer>> buffer =
      llvm::MemoryBuffer::getFile(indexPath);
  if (!buffer) {
    error = "cannot open '" + indexPath.str() + "': " +
            buffer.getError().message();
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
  if (const json::Array *plans = root->getArray("plans")) {
    for (const json::Value &value : *plans) {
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

  if (const json::Array *internalize = wanted->getArray("internalize")) {
    for (const json::Value &value : *internalize) {
      const json::Object *object = value.getAsObject();
      if (!object)
        continue;
      Candidate candidate;
      candidate.name = getString(*object, "name");
      candidate.kind = getString(*object, "kind", "function");
      if (!candidate.name.empty())
        candidates.push_back(std::move(candidate));
    }
  }
  return true;
}

void writeStats(StringRef statsPath, StringRef moduleLabel,
                const std::vector<Internalized> &internalized,
                const std::vector<Skipped> &skipped) {
  std::string text;
  llvm::raw_string_ostream os(text);
  json::OStream j(os, 2);
  j.object([&] {
    j.attribute("schema", "cir-internalize-index");
    j.attribute("schema_version", 1);
    j.attribute("module", moduleLabel);
    j.attributeArray("internalized", [&] {
      for (const Internalized &entry : internalized) {
        j.object([&] {
          j.attribute("name", entry.name);
          j.attribute("kind", entry.kind);
        });
      }
    });
    j.attributeArray("skipped", [&] {
      for (const Skipped &entry : skipped) {
        j.object([&] {
          j.attribute("name", entry.name);
          j.attribute("reason", entry.reason);
        });
      }
    });
    j.attributeObject("counts", [&] {
      unsigned functions = 0;
      unsigned globals = 0;
      for (const Internalized &entry : internalized) {
        if (entry.kind == "function")
          ++functions;
        else if (entry.kind == "global")
          ++globals;
      }
      j.attribute("functions", functions);
      j.attribute("globals", globals);
      j.attribute("skipped", static_cast<uint64_t>(skipped.size()));
    });
  });
  os.flush();

  std::error_code ec;
  llvm::raw_fd_ostream file(statsPath, ec, llvm::sys::fs::OF_Text);
  if (ec)
    llvm::errs() << "cir-internalize-index: cannot open '" << statsPath
                 << "': " << ec.message() << "\n";
  else
    file << text << '\n';
}

struct CIRInternalizeIndexPass
    : public impl::CIRInternalizeIndexBase<CIRInternalizeIndexPass> {
  void runOnOperation() override;
};

} // namespace

void CIRInternalizeIndexPass::runOnOperation() {
  ModuleOp module = getOperation();
  StringRef indexFile = indexPath.getValue();
  StringRef wantedModule = moduleLabel.getValue();
  if (indexFile.empty() || wantedModule.empty()) {
    module.emitError(
        "cir-internalize-index requires both 'index' and 'module'");
    signalPassFailure();
    return;
  }

  std::vector<Candidate> candidates;
  std::string error;
  if (!loadPlan(indexFile, wantedModule, candidates, error)) {
    module.emitError("cir-internalize-index: ") << error;
    signalPassFailure();
    return;
  }

  std::vector<Internalized> internalized;
  std::vector<Skipped> skipped;
  MLIRContext *context = module.getContext();

  for (const Candidate &candidate : candidates) {
    Operation *symbol = SymbolTable::lookupSymbolIn(module, candidate.name);
    if (!symbol) {
      skipped.push_back({candidate.name, "symbol_not_found"});
      continue;
    }

    if (candidate.kind == "function") {
      auto function = dyn_cast<cir::FuncOp>(symbol);
      if (!function) {
        skipped.push_back({candidate.name, "kind_mismatch"});
        continue;
      }
      function.setLinkageAttr(cir::GlobalLinkageKindAttr::get(
          context, cir::GlobalLinkageKind::InternalLinkage));
      // LLVM requires default visibility for local linkage.
      function.setGlobalVisibility(cir::VisibilityKind::Default);
    } else {
      auto global = dyn_cast<cir::GlobalOp>(symbol);
      if (!global) {
        skipped.push_back({candidate.name, "kind_mismatch"});
        continue;
      }
      global.setLinkageAttr(cir::GlobalLinkageKindAttr::get(
          context, cir::GlobalLinkageKind::InternalLinkage));
      global.setGlobalVisibility(cir::VisibilityKind::Default);
    }

    SymbolTable::setSymbolVisibility(symbol, SymbolTable::Visibility::Private);
    internalized.push_back({candidate.name, candidate.kind});
  }

  StringRef statsFile = statsPath.getValue();
  if (!statsFile.empty())
    writeStats(statsFile, wantedModule, internalized, skipped);
}

std::unique_ptr<Pass> mlir::createCIRInternalizeIndexPass() {
  return std::make_unique<CIRInternalizeIndexPass>();
}
