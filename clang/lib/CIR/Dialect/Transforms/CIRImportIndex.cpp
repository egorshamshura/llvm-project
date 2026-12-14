//===- CIRImportIndex.cpp - Import functions from a CIR LTO index ---------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// ThinLTO-style function importing for CIR.
//
// `cir-lto-index` decides which cross-module direct callees are small enough
// to import. This pass reads that per-module import list, parses the source
// CIR modules, computes the dependency closure of each imported function and
// clones the closure into the caller module:
//
//   - internal functions/globals are imported recursively and renamed with an
//     `__cir_import_<module>_` prefix;
//   - external definitions stay external, but declarations are materialized;
//   - direct calls in the caller to an imported root are redirected to the
//     local clone;
//   - clones get internal linkage; index import candidates already exclude
//     `no_inline` functions, so the MLIR inliner may inline safe roots.
//
// The source CIR for module `foo` is expected at `<cir-dir>/foo.cir`.
//
//===----------------------------------------------------------------------===//

#include "mlir/IR/Builders.h"
#include "mlir/IR/BuiltinOps.h"
#include "mlir/IR/IRMapping.h"
#include "mlir/IR/SymbolTable.h"
#include "mlir/Parser/Parser.h"
#include "mlir/Pass/Pass.h"
#include "clang/CIR/Dialect/IR/CIRDialect.h"
#include "clang/CIR/Dialect/Passes.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/Support/FileSystem.h"
#include "llvm/Support/JSON.h"
#include "llvm/Support/MemoryBuffer.h"
#include "llvm/Support/Path.h"
#include "llvm/Support/raw_ostream.h"

#include <map>
#include <optional>
#include <set>
#include <string>
#include <vector>

using namespace mlir;
using namespace cir;

namespace json = llvm::json;

namespace mlir {
#define GEN_PASS_DECL
#include "clang/CIR/Dialect/Passes.h.inc"
#define GEN_PASS_DEF_CIRIMPORTINDEX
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

std::string sanitizeIdentifier(StringRef text) {
  std::string result;
  result.reserve(text.size());
  for (char character : text)
    result.push_back(llvm::isAlnum(character) ? character : '_');
  return result;
}

struct ImportCandidate {
  std::string caller;
  std::string callee;
  // Aliasee whose body is imported; equal to `callee` for ordinary calls.
  std::string importName;
  std::string module;
  std::string linkage;
  std::string type;
  unsigned ops = 0;
};

struct ImportedSymbol {
  std::string name;
  std::string module;
  std::string clone;
  std::string kind;
  bool root = false;
};

struct Declaration {
  std::string name;
  std::string module;
  std::string kind;
};

struct RedirectedCall {
  std::string caller;
  std::string from;
  std::string to;
};

struct SkippedImport {
  std::string callee;
  std::string module;
  std::string reason;
};

struct ImportStats {
  std::vector<ImportedSymbol> imported;
  std::vector<Declaration> declarations;
  std::vector<RedirectedCall> redirected;
  std::vector<SkippedImport> skipped;
};

bool loadImportPlan(StringRef indexPath, StringRef wantedModule,
                    std::vector<ImportCandidate> &candidates,
                    std::string &error) {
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

  if (const json::Array *imports = wanted->getArray("import_candidates")) {
    for (const json::Value &value : *imports) {
      const json::Object *object = value.getAsObject();
      if (!object)
        continue;
      ImportCandidate candidate;
      candidate.caller = getString(*object, "caller");
      candidate.callee = getString(*object, "callee");
      candidate.importName = getString(*object, "import_name",
                                       candidate.callee);
      candidate.module =
          labelForPath(getString(*object, "callee_module"));
      candidate.linkage = getString(*object, "linkage", "external");
      candidate.type = getString(*object, "type");
      candidate.ops = getUInt(*object, "ops");
      if (!candidate.callee.empty() && !candidate.module.empty())
        candidates.push_back(std::move(candidate));
    }
  }
  return true;
}

//===----------------------------------------------------------------------===//
// Symbol dependency collection
//===----------------------------------------------------------------------===//

void collectAttributeSymbols(Attribute attr,
                             llvm::SmallVectorImpl<std::string> &names) {
  if (!attr)
    return;
  if (auto flat = dyn_cast<FlatSymbolRefAttr>(attr)) {
    names.push_back(flat.getValue().str());
    return;
  }
  if (auto symbol = dyn_cast<SymbolRefAttr>(attr)) {
    names.push_back(symbol.getLeafReference().getValue().str());
    return;
  }
  if (auto array = dyn_cast<ArrayAttr>(attr)) {
    for (Attribute element : array)
      collectAttributeSymbols(element, names);
    return;
  }
  if (auto dictionary = dyn_cast<DictionaryAttr>(attr)) {
    for (NamedAttribute entry : dictionary)
      collectAttributeSymbols(entry.getValue(), names);
    return;
  }
  if (auto view = dyn_cast<cir::GlobalViewAttr>(attr)) {
    names.push_back(view.getSymbol().getValue().str());
    return;
  }
  if (auto array = dyn_cast<cir::ConstArrayAttr>(attr)) {
    collectAttributeSymbols(array.getElts(), names);
    return;
  }
  if (auto record = dyn_cast<cir::ConstRecordAttr>(attr)) {
    for (Attribute member : record.getMembers())
      collectAttributeSymbols(member, names);
    return;
  }
  if (auto vector = dyn_cast<cir::ConstVectorAttr>(attr)) {
    for (Attribute element : vector.getElts())
      collectAttributeSymbols(element, names);
    return;
  }
}

void collectOperationSymbols(Operation *root,
                             llvm::SmallVectorImpl<std::string> &names) {
  root->walk([&](Operation *operation) {
    for (NamedAttribute attr : operation->getAttrs())
      collectAttributeSymbols(attr.getValue(), names);
  });
}

/// Dependency closure for one source module. Keeps source-module operations
/// alive through `source` while the caller owns the parsed module.
struct ModuleDeps {
  ModuleOp source;
  std::string module;
  std::set<std::string> roots;
  std::set<std::string> visited;
  std::map<std::string, cir::FuncOp> functions;
  std::map<std::string, cir::GlobalOp> globals;
  std::set<std::string> declarations;
  std::vector<std::string> functionOrder;
  std::vector<std::string> globalOrder;
  std::string error;

  bool importFunction(cir::FuncOp function) {
    std::string name = function.getSymName().str();
    if (functions.count(name))
      return true;
    functions.emplace(name, function);
    functionOrder.push_back(name);

    llvm::SmallVector<std::string, 16> symbols;
    collectOperationSymbols(function.getOperation(), symbols);
    for (const std::string &symbol : symbols)
      if (!processSymbol(symbol))
        return false;
    return true;
  }

  bool importGlobal(cir::GlobalOp global) {
    std::string name = global.getSymName().str();
    if (globals.count(name))
      return true;
    globals.emplace(name, global);
    globalOrder.push_back(name);

    llvm::SmallVector<std::string, 16> symbols;
    collectOperationSymbols(global.getOperation(), symbols);
    for (const std::string &symbol : symbols)
      if (!processSymbol(symbol))
        return false;
    return true;
  }

  bool processSymbol(StringRef name) {
    std::string key = name.str();
    if (!visited.insert(key).second)
      return true;

    Operation *symbol = SymbolTable::lookupSymbolIn(source, key);
    if (!symbol) {
      error = "unresolved symbol '" + key + "'";
      return false;
    }

    if (auto function = dyn_cast<cir::FuncOp>(symbol)) {
      if (function.isDeclaration()) {
        declarations.insert(key);
        return true;
      }
      if (roots.count(key) || cir::isLocalLinkage(function.getLinkage()))
        return importFunction(function);
      declarations.insert(key);
      return true;
    }

    if (auto global = dyn_cast<cir::GlobalOp>(symbol)) {
      if (global.isDeclarationForLinker() || !global.getInitialValue()) {
        declarations.insert(key);
        return true;
      }
      if (cir::isLocalLinkage(global.getLinkage()))
        return importGlobal(global);
      declarations.insert(key);
      return true;
    }

    error = "unsupported symbol kind for '" + key + "'";
    return false;
  }
};

//===----------------------------------------------------------------------===//
// Symbol rewriting
//===----------------------------------------------------------------------===//

Attribute rewriteAttribute(Attribute attr,
                           const std::map<std::string, std::string> &renames) {
  if (!attr)
    return attr;

  if (auto flat = dyn_cast<FlatSymbolRefAttr>(attr)) {
    auto it = renames.find(flat.getValue().str());
    if (it == renames.end())
      return attr;
    return FlatSymbolRefAttr::get(attr.getContext(), it->second);
  }

  if (auto array = dyn_cast<ArrayAttr>(attr)) {
    llvm::SmallVector<Attribute, 8> elements;
    bool changed = false;
    for (Attribute element : array) {
      Attribute rewritten = rewriteAttribute(element, renames);
      changed |= rewritten != element;
      elements.push_back(rewritten);
    }
    return changed ? ArrayAttr::get(attr.getContext(), elements) : attr;
  }

  if (auto dictionary = dyn_cast<DictionaryAttr>(attr)) {
    llvm::SmallVector<NamedAttribute, 8> entries;
    bool changed = false;
    for (NamedAttribute entry : dictionary) {
      Attribute rewritten = rewriteAttribute(entry.getValue(), renames);
      changed |= rewritten != entry.getValue();
      entries.push_back({entry.getName(), rewritten});
    }
    return changed ? DictionaryAttr::get(attr.getContext(), entries) : attr;
  }

  if (auto view = dyn_cast<cir::GlobalViewAttr>(attr)) {
    auto it = renames.find(view.getSymbol().getValue().str());
    if (it == renames.end())
      return attr;
    return cir::GlobalViewAttr::get(
        view.getType(), FlatSymbolRefAttr::get(attr.getContext(), it->second),
        view.getIndices(), view.getAddressPoint());
  }

  if (auto array = dyn_cast<cir::ConstArrayAttr>(attr)) {
    Attribute elements = array.getElts();
    Attribute rewritten = rewriteAttribute(elements, renames);
    if (rewritten == elements)
      return attr;
    if (auto arrayType = dyn_cast<cir::ArrayType>(array.getType()))
      return cir::ConstArrayAttr::get(arrayType, rewritten);
    return attr;
  }

  if (auto record = dyn_cast<cir::ConstRecordAttr>(attr)) {
    ArrayAttr members = record.getMembers();
    Attribute rewritten = rewriteAttribute(members, renames);
    if (rewritten == members)
      return attr;
    if (auto recordType = dyn_cast<cir::RecordType>(record.getType()))
      return cir::ConstRecordAttr::get(recordType,
                                       cast<ArrayAttr>(rewritten));
    return attr;
  }

  if (auto vector = dyn_cast<cir::ConstVectorAttr>(attr)) {
    ArrayAttr elements = vector.getElts();
    Attribute rewritten = rewriteAttribute(elements, renames);
    if (rewritten == elements)
      return attr;
    if (auto vectorType = dyn_cast<cir::VectorType>(vector.getType()))
      return cir::ConstVectorAttr::get(vectorType,
                                       cast<ArrayAttr>(rewritten));
    return attr;
  }

  return attr;
}

void rewriteSymbolAttrs(
    Operation *root, const std::map<std::string, std::string> &renames) {
  root->walk([&](Operation *operation) {
    llvm::SmallVector<NamedAttribute, 4> updates;
    for (NamedAttribute attr : operation->getAttrs()) {
      // The clone's own symbol name was assigned by the caller.
      if (attr.getName() == "sym_name")
        continue;
      Attribute rewritten = rewriteAttribute(attr.getValue(), renames);
      if (rewritten != attr.getValue())
        updates.push_back({attr.getName(), rewritten});
    }
    for (NamedAttribute &update : updates)
      operation->setAttr(update.getName(), update.getValue());
  });
}

void writeStats(StringRef statsPath, StringRef moduleLabel,
                const ImportStats &stats) {
  std::string text;
  llvm::raw_string_ostream os(text);
  json::OStream j(os, 2);
  j.object([&] {
    j.attribute("schema", "cir-import-index");
    j.attribute("schema_version", 1);
    j.attribute("module", moduleLabel);
    j.attributeArray("imported_functions", [&] {
      for (const ImportedSymbol &symbol : stats.imported) {
        if (symbol.kind != "function")
          continue;
        j.object([&] {
          j.attribute("name", symbol.name);
          j.attribute("module", symbol.module);
          j.attribute("clone", symbol.clone);
          j.attribute("root", symbol.root);
        });
      }
    });
    j.attributeArray("imported_globals", [&] {
      for (const ImportedSymbol &symbol : stats.imported) {
        if (symbol.kind != "global")
          continue;
        j.object([&] {
          j.attribute("name", symbol.name);
          j.attribute("module", symbol.module);
          j.attribute("clone", symbol.clone);
        });
      }
    });
    j.attributeArray("declarations", [&] {
      for (const Declaration &declaration : stats.declarations) {
        j.object([&] {
          j.attribute("name", declaration.name);
          j.attribute("module", declaration.module);
          j.attribute("kind", declaration.kind);
        });
      }
    });
    j.attributeArray("redirected_calls", [&] {
      for (const RedirectedCall &call : stats.redirected) {
        j.object([&] {
          j.attribute("caller", call.caller);
          j.attribute("from", call.from);
          j.attribute("to", call.to);
        });
      }
    });
    j.attributeArray("skipped", [&] {
      for (const SkippedImport &skip : stats.skipped) {
        j.object([&] {
          j.attribute("callee", skip.callee);
          j.attribute("module", skip.module);
          j.attribute("reason", skip.reason);
        });
      }
    });
    j.attributeObject("counts", [&] {
      unsigned functions = 0;
      unsigned globals = 0;
      for (const ImportedSymbol &symbol : stats.imported) {
        if (symbol.kind == "function")
          ++functions;
        else if (symbol.kind == "global")
          ++globals;
      }
      j.attribute("functions", functions);
      j.attribute("globals", globals);
      j.attribute("declarations", static_cast<uint64_t>(stats.declarations.size()));
      j.attribute("redirected_calls",
                  static_cast<uint64_t>(stats.redirected.size()));
      j.attribute("skipped", static_cast<uint64_t>(stats.skipped.size()));
    });
  });
  os.flush();

  std::error_code ec;
  llvm::raw_fd_ostream file(statsPath, ec, llvm::sys::fs::OF_Text);
  if (ec)
    llvm::errs() << "cir-import-index: cannot open '" << statsPath
                 << "': " << ec.message() << "\n";
  else
    file << text << '\n';
}

struct CIRImportIndexPass
    : public impl::CIRImportIndexBase<CIRImportIndexPass> {
  void runOnOperation() override;
};

} // namespace

void CIRImportIndexPass::runOnOperation() {
  ModuleOp caller = getOperation();
  StringRef indexFile = indexPath.getValue();
  StringRef wantedModule = moduleLabel.getValue();
  StringRef sourceDir = cirDir.getValue();
  if (indexFile.empty() || wantedModule.empty() || sourceDir.empty()) {
    caller.emitError(
        "cir-import-index requires 'index', 'module' and 'cir-dir'");
    signalPassFailure();
    return;
  }

  std::vector<ImportCandidate> candidates;
  std::string error;
  if (!loadImportPlan(indexFile, wantedModule, candidates, error)) {
    caller.emitError("cir-import-index: ") << error;
    signalPassFailure();
    return;
  }

  ImportStats stats;
  if (candidates.empty()) {
    if (!statsPath.getValue().empty())
      writeStats(statsPath.getValue(), wantedModule, stats);
    return;
  }

  std::map<std::string, std::vector<const ImportCandidate *>> byModule;
  for (const ImportCandidate &candidate : candidates)
    byModule[candidate.module].push_back(&candidate);

  struct ModuleWork {
    std::string module;
    OwningOpRef<ModuleOp> source;
    ModuleDeps deps;
  };
  std::vector<ModuleWork> works;
  MLIRContext *context = caller.getContext();

  for (auto &entry : byModule) {
    const std::string &module = entry.first;
    std::string path =
        (sourceDir + "/" + module + ".cir").str();
    OwningOpRef<ModuleOp> source = mlir::parseSourceFile<ModuleOp>(path, context);
    if (!source) {
      for (const ImportCandidate *candidate : entry.second)
        stats.skipped.push_back({candidate->callee, module,
                                 "source_unavailable"});
      continue;
    }

    ModuleWork work;
    work.module = module;
    work.source = std::move(source);
    work.deps.source = work.source.get();
    work.deps.module = module;
    for (const ImportCandidate *candidate : entry.second)
      work.deps.roots.insert(candidate->importName);

    for (const ImportCandidate *candidate : entry.second) {
      Operation *symbol = SymbolTable::lookupSymbolIn(
          work.source.get(), candidate->importName);
      auto function = dyn_cast_or_null<cir::FuncOp>(symbol);
      if (!function || function.isDeclaration()) {
        stats.skipped.push_back(
            {candidate->callee, module, "definition_not_found"});
        continue;
      }
      if (!work.deps.importFunction(function)) {
        stats.skipped.push_back(
            {candidate->callee, module, work.deps.error});
        work.deps.error.clear();
      }
    }
    works.push_back(std::move(work));
  }

  // Assign collision-free names to every imported symbol before cloning.
  std::set<std::string> usedNames;
  std::map<std::string, std::string> rootRenames;
  std::vector<std::pair<Operation *, std::string>> clones;
  std::vector<std::pair<ModuleDeps *, std::string>> declarationSources;

  auto uniqueName = [&](StringRef original) {
    std::string base = "__cir_import_" + sanitizeIdentifier(original);
    std::string name = base;
    unsigned suffix = 1;
    while (SymbolTable::lookupSymbolIn(caller, name) ||
           usedNames.count(name))
      name = base + "_" + std::to_string(suffix++);
    usedNames.insert(name);
    return name;
  };

  for (ModuleWork &work : works) {
    std::map<std::string, std::string> renames;
    auto prefix = [&](StringRef name) {
      return sanitizeIdentifier(work.module) + "_" + name.str();
    };

    for (const std::string &name : work.deps.functionOrder) {
      std::string clone = uniqueName(prefix(name));
      renames[name] = clone;
      if (work.deps.roots.count(name))
        rootRenames[name] = clone;
      stats.imported.push_back({name, work.module, clone, "function",
                                work.deps.roots.count(name) != 0});
    }
    for (const std::string &name : work.deps.globalOrder) {
      std::string clone = uniqueName(prefix(name));
      renames[name] = clone;
      stats.imported.push_back(
          {name, work.module, clone, "global", /*root=*/false});
    }

    IRMapping mapping;
    OpBuilder builder(caller.getBodyRegion());
    builder.setInsertionPointToEnd(caller.getBody());

    for (const std::string &name : work.deps.globalOrder) {
      cir::GlobalOp source = work.deps.globals[name];
      Operation *clone = source->clone(mapping);
      clone->setAttr("sym_name",
                     StringAttr::get(context, renames[name]));
      auto cloneGlobal = cast<cir::GlobalOp>(clone);
      cloneGlobal.setLinkageAttr(cir::GlobalLinkageKindAttr::get(
          context, cir::GlobalLinkageKind::InternalLinkage));
      // LLVM requires default visibility for local linkage.
      cloneGlobal.setGlobalVisibility(cir::VisibilityKind::Default);
      SymbolTable::setSymbolVisibility(cloneGlobal,
                                       SymbolTable::Visibility::Private);
      rewriteSymbolAttrs(clone, renames);
      builder.insert(clone);
    }

    for (const std::string &name : work.deps.functionOrder) {
      cir::FuncOp source = work.deps.functions[name];
      Operation *clone = source->clone(mapping);
      clone->setAttr("sym_name",
                     StringAttr::get(context, renames[name]));
      auto cloneFunction = cast<cir::FuncOp>(clone);
      cloneFunction.setLinkageAttr(cir::GlobalLinkageKindAttr::get(
          context, cir::GlobalLinkageKind::InternalLinkage));
      // LLVM requires default visibility for local linkage.
      cloneFunction.setGlobalVisibility(cir::VisibilityKind::Default);
      SymbolTable::setSymbolVisibility(cloneFunction,
                                       SymbolTable::Visibility::Private);
      rewriteSymbolAttrs(clone, renames);
      builder.insert(clone);
    }

    for (const std::string &name : work.deps.declarations)
      declarationSources.push_back({&work.deps, name});
  }

  // A call through an alias imports the aliasee body, but the call site keeps
  // the alias spelling. Redirect both spellings to the same local clone.
  for (const ImportCandidate &candidate : candidates) {
    if (candidate.importName.empty() ||
        candidate.importName == candidate.callee)
      continue;
    auto clone = rootRenames.find(candidate.importName);
    if (clone != rootRenames.end())
      rootRenames[candidate.callee] = clone->second;
  }

  // Materialize external declarations used by imported bodies.
  std::set<std::string> materialized;
  OpBuilder builder(caller.getBodyRegion());
  builder.setInsertionPointToEnd(caller.getBody());
  for (auto &entry : declarationSources) {
    ModuleDeps &deps = *entry.first;
    const std::string &name = entry.second;
    if (materialized.count(name))
      continue;
    if (SymbolTable::lookupSymbolIn(caller, name))
      continue;
    Operation *symbol = SymbolTable::lookupSymbolIn(deps.source, name);
    if (!symbol)
      continue;

    if (auto function = dyn_cast<cir::FuncOp>(symbol)) {
      cir::FuncOp declaration = cir::FuncOp::create(
          builder, caller.getLoc(), name, function.getFunctionType());
      declaration.setLinkageAttr(cir::GlobalLinkageKindAttr::get(
          context, cir::GlobalLinkageKind::ExternalLinkage));
      SymbolTable::setSymbolVisibility(declaration,
                                       SymbolTable::Visibility::Private);
      stats.declarations.push_back({name, deps.module, "function"});
      materialized.insert(name);
      continue;
    }

    if (auto global = dyn_cast<cir::GlobalOp>(symbol)) {
      IRMapping mapping;
      Operation *clone = global->clone(mapping);
      clone->setAttr("sym_name", StringAttr::get(context, name));
      clone->removeAttr("initial_value");
      for (Region &region : clone->getRegions()) {
        region.dropAllReferences();
        region.getBlocks().clear();
      }
      auto cloneGlobal = cast<cir::GlobalOp>(clone);
      cloneGlobal.setLinkageAttr(cir::GlobalLinkageKindAttr::get(
          context, cir::GlobalLinkageKind::ExternalLinkage));
      SymbolTable::setSymbolVisibility(cloneGlobal,
                                       SymbolTable::Visibility::Private);
      builder.insert(clone);
      stats.declarations.push_back({name, deps.module, "global"});
      materialized.insert(name);
    }
  }

  // Redirect direct calls to imported roots at the local clones.
  for (cir::FuncOp function : caller.getOps<cir::FuncOp>()) {
    function.walk([&](cir::CallOp call) {
      std::optional<StringRef> callee = call.getCallee();
      if (!callee)
        return;
      auto it = rootRenames.find(callee->str());
      if (it == rootRenames.end())
        return;
      std::string callerName = function.getSymName().str();
      stats.redirected.push_back({callerName, callee->str(), it->second});
      call->setAttr("callee",
                    FlatSymbolRefAttr::get(context, it->second));
    });
  }

  StringRef statsFile = statsPath.getValue();
  if (!statsFile.empty())
    writeStats(statsFile, wantedModule, stats);
}

std::unique_ptr<Pass> mlir::createCIRImportIndexPass() {
  return std::make_unique<CIRImportIndexPass>();
}
