//===- CIREmitSummary.cpp - Emit a versioned CIR module summary ---------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// This pass emits a versioned JSON summary of a CIR module: functions and their
// signatures, globals and their initializers, the record/type table, the call
// graph and the targets of indirect calls. It is the first stage of the
// cross-module (ThinLTO-like) pipeline: a later index pass consumes one summary
// per translation unit.
//
//===----------------------------------------------------------------------===//

#include "mlir/IR/BuiltinOps.h"
#include "mlir/IR/SymbolTable.h"
#include "mlir/Pass/Pass.h"
#include "clang/Basic/Version.h"
#include "clang/CIR/Dialect/IR/CIRDialect.h"
#include "clang/CIR/Dialect/Passes.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/Support/FileSystem.h"
#include "llvm/Support/JSON.h"
#include "llvm/Support/raw_ostream.h"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <tuple>
#include <vector>

using namespace mlir;
using namespace cir;

namespace mlir {
#define GEN_PASS_DECL
#include "clang/CIR/Dialect/Passes.h.inc"
#define GEN_PASS_DEF_CIREMITSUMMARY
#include "clang/CIR/Dialect/Passes.h.inc"
} // namespace mlir

namespace {

constexpr unsigned kSchemaVersion = 1;

//===----------------------------------------------------------------------===//
// Small formatting helpers
//===----------------------------------------------------------------------===//

std::string printType(Type type) {
  std::string text;
  llvm::raw_string_ostream os(text);
  type.print(os);
  os.flush();
  return text;
}

std::string printAttr(Attribute attr) {
  if (!attr)
    return {};
  std::string text;
  llvm::raw_string_ostream os(text);
  attr.print(os);
  os.flush();
  return text;
}

std::string printLocation(Location loc) {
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

std::string stringAttr(Operation *op, StringRef name) {
  if (auto attr = op->getAttrOfType<StringAttr>(name))
    return attr.getValue().str();
  return {};
}

std::optional<int64_t> intAttr(Operation *op, StringRef name) {
  if (auto attr = op->getAttrOfType<IntegerAttr>(name))
    return attr.getInt();
  return std::nullopt;
}

StringRef initializerKind(Attribute attr) {
  if (!attr)
    return "none";
  if (isa<cir::ConstArrayAttr>(attr))
    return "const_array";
  if (isa<cir::ConstRecordAttr>(attr))
    return "const_record";
  if (isa<cir::ConstVectorAttr>(attr))
    return "const_vector";
  if (isa<cir::VTableAttr>(attr))
    return "vtable";
  if (isa<cir::GlobalViewAttr>(attr))
    return "global_view";
  if (isa<cir::ZeroAttr>(attr))
    return "zero";
  if (isa<IntegerAttr>(attr) || isa<FloatAttr>(attr))
    return "scalar";
  return "other";
}

//===----------------------------------------------------------------------===//
// Soundness facts for cross-module optimization
//===----------------------------------------------------------------------===//

/// Facts that decide whether a global's contents may change after
/// initialization. `written` means the module stores through the global's
/// address; `escaped` means the address reaches code or memory where an
/// unknown write could happen.
struct GlobalFacts {
  bool written = false;
  bool escaped = false;
};

/// Module-local facts used to decide whether cloning a function would
/// duplicate mutable state. A non-constant local global that the module never
/// writes and whose address never escapes is effectively read-only and can be
/// cloned safely (for example a static lookup table).
struct GlobalSafety {
  bool local = false;
  bool constant = false;
  bool written = false;
  bool escaped = false;
  bool tls = false;
  bool guarded = false;
};

/// A stable structural fingerprint of a function body. Locations and AST
/// attributes are excluded so that identical ODR bodies compiled in different
/// TUs hash equally; operation names, symbol references and constant values
/// are included so an ODR violation is visible to the index.
std::string functionBodyFingerprint(cir::FuncOp func) {
  if (func.isDeclaration())
    return {};
  std::string text;
  func.getBody().walk([&](Operation *op) {
    text += op->getName().getStringRef().str();
    std::vector<std::string> attrs;
    for (NamedAttribute attr : op->getAttrs()) {
      StringRef name = attr.getName().strref();
      if (name == "loc" || name == "ast" || name == "sym_name" ||
          name == "type_metadata" || name == "cir.target-features")
        continue;
      attrs.push_back(name.str() + "=" + printAttr(attr.getValue()));
    }
    llvm::sort(attrs);
    text += '[';
    for (const std::string &attr : attrs) {
      text += attr;
      text += ';';
    }
    text += ']';
  });

  uint64_t hash = 1469598103934665603ull;
  for (unsigned char character : text) {
    hash ^= character;
    hash *= 1099511628211ull;
  }
  char buffer[17];
  std::snprintf(buffer, sizeof(buffer), "%016llx",
                static_cast<unsigned long long>(hash));
  return std::string(buffer);
}

bool operationUsesVarArgs(StringRef name) {
  return name.starts_with("cir.va_start") || name.starts_with("cir.va_end") ||
         name.starts_with("cir.va_copy") || name.starts_with("cir.va_arg");
}

bool operationUsesEH(StringRef name) {
  return name.starts_with("cir.try") || name.starts_with("cir.throw") ||
         name.starts_with("cir.resume") || name.starts_with("cir.eh.") ||
         name.starts_with("cir.begin_cleanup") ||
         name.starts_with("cir.end_cleanup") ||
         name.starts_with("cir.begin_catch") ||
         name.starts_with("cir.end_catch") ||
         name.starts_with("cir.catch_param") ||
         name.starts_with("cir.init_catch") ||
         name.starts_with("cir.construct_catch_param");
}

void collectGlobalViewTargets(Attribute attr, ModuleOp module,
                              llvm::SmallPtrSetImpl<Operation *> &functions,
                              llvm::SmallPtrSetImpl<Operation *> &globals);

bool typeContainsFunctionPointer(Type type) {
  if (!type)
    return false;
  if (auto pointer = dyn_cast<cir::PointerType>(type))
    return isa<cir::FuncType>(pointer.getPointee());
  if (auto array = dyn_cast<cir::ArrayType>(type))
    return typeContainsFunctionPointer(array.getElementType());
  if (auto record = dyn_cast<cir::RecordType>(type)) {
    for (Type member : record.getMembers())
      if (typeContainsFunctionPointer(member))
        return true;
    return false;
  }
  if (auto vector = dyn_cast<cir::VectorType>(type))
    return typeContainsFunctionPointer(vector.getElementType());
  return false;
}

/// Check that every function-pointer-typed slot in `attr` names a function.
/// `targets`, when provided, receives the named functions. This is the
/// structural half of exactness: a table with a null entry or an entry that
/// points at another global is not exact.
bool initializerTargetsExact(Type type, Attribute attr, ModuleOp module,
                             llvm::SmallPtrSetImpl<Operation *> *targets) {
  if (!type)
    return false;

  if (auto pointer = dyn_cast<cir::PointerType>(type)) {
    if (!isa<cir::FuncType>(pointer.getPointee()))
      return true;
    auto view = dyn_cast_or_null<cir::GlobalViewAttr>(attr);
    if (!view)
      return false;
    Operation *symbol = SymbolTable::lookupSymbolIn(module, view.getSymbol());
    if (!symbol || !isa<cir::FuncOp>(symbol))
      return false;
    if (targets)
      targets->insert(symbol);
    return true;
  }

  if (attr && isa<cir::ZeroAttr>(attr))
    return !typeContainsFunctionPointer(type);

  if (auto array = dyn_cast<cir::ArrayType>(type)) {
    auto constArray = dyn_cast_or_null<cir::ConstArrayAttr>(attr);
    if (!constArray)
      return !typeContainsFunctionPointer(array.getElementType());
    Attribute elementsAttr = constArray.getElts();
    if (isa<StringAttr>(elementsAttr))
      return !typeContainsFunctionPointer(array.getElementType());
    auto elements = dyn_cast<ArrayAttr>(elementsAttr);
    if (!elements)
      return false;
    for (Attribute element : elements)
      if (!initializerTargetsExact(array.getElementType(), element, module,
                                   targets))
        return false;
    if (constArray.getTrailingZerosNum() > 0 &&
        typeContainsFunctionPointer(array.getElementType()))
      return false;
    return true;
  }

  if (auto record = dyn_cast<cir::RecordType>(type)) {
    auto constRecord = dyn_cast_or_null<cir::ConstRecordAttr>(attr);
    if (!constRecord)
      return !typeContainsFunctionPointer(type);
    ArrayAttr members = constRecord.getMembers();
    ArrayRef<Type> memberTypes = record.getMembers();
    for (size_t i = 0; i < memberTypes.size(); ++i) {
      Attribute memberAttr = i < members.size() ? members[i] : Attribute();
      if (!initializerTargetsExact(memberTypes[i], memberAttr, module, targets))
        return false;
    }
    return true;
  }

  if (auto vector = dyn_cast<cir::VectorType>(type)) {
    auto constVector = dyn_cast_or_null<cir::ConstVectorAttr>(attr);
    if (!constVector)
      return !typeContainsFunctionPointer(type);
    for (Attribute element : constVector.getElts())
      if (!initializerTargetsExact(vector.getElementType(), element, module,
                                   targets))
        return false;
    return true;
  }

  return true;
}

/// Collect function targets of an array-of-function-pointers initializer in
/// slot order. A flat order is only meaningful when every array slot is a
/// direct function reference, so anything else returns false and callers keep
/// using the unordered target set.
bool initializerTargetsInOrder(Type type, Attribute attr, ModuleOp module,
                               llvm::SmallVectorImpl<std::string> &targets) {
  auto array = dyn_cast<cir::ArrayType>(type);
  if (!array)
    return false;
  auto elementPointer = dyn_cast<cir::PointerType>(array.getElementType());
  if (!elementPointer || !isa<cir::FuncType>(elementPointer.getPointee()))
    return false;
  auto constArray = dyn_cast_or_null<cir::ConstArrayAttr>(attr);
  if (!constArray || constArray.getTrailingZerosNum() > 0)
    return false;
  auto elements = dyn_cast<ArrayAttr>(constArray.getElts());
  if (!elements || elements.size() != static_cast<size_t>(array.getSize()))
    return false;

  targets.clear();
  for (Attribute element : elements) {
    auto view = dyn_cast_or_null<cir::GlobalViewAttr>(element);
    if (!view)
      return false;
    Operation *symbol = SymbolTable::lookupSymbolIn(module, view.getSymbol());
    if (!symbol || !isa<cir::FuncOp>(symbol))
      return false;
    targets.push_back(cast<cir::FuncOp>(symbol).getSymName().str());
  }
  return true;
}

/// Collect the function-pointer slots of a C++ vtable initializer. Each inner
/// vector starts at that vtable's address point; empty strings mark entries
/// that are not direct function references (offsets, RTTI, null).
bool collectVTableSlots(
    Attribute attr, ModuleOp module,
    llvm::SmallVectorImpl<llvm::SmallVector<std::string, 8>> &groups) {
  auto vtable = dyn_cast_or_null<cir::VTableAttr>(attr);
  if (!vtable)
    return false;
  ArrayAttr data = vtable.getData();
  ArrayAttr addressPoints = vtable.getAddressPoints();
  if (!data || !addressPoints || data.size() != addressPoints.size())
    return false;

  for (size_t i = 0; i < data.size(); ++i) {
    auto entries = dyn_cast<cir::ConstArrayAttr>(data[i]);
    auto addressPoint = dyn_cast<cir::AddressPointAttr>(addressPoints[i]);
    if (!entries || !addressPoint)
      return false;
    auto elements = dyn_cast<ArrayAttr>(entries.getElts());
    int32_t offset = addressPoint.getOffset();
    if (!elements || offset < 0 ||
        static_cast<size_t>(offset) >= elements.size())
      return false;

    llvm::SmallVector<std::string, 8> slots;
    for (size_t j = static_cast<size_t>(offset); j < elements.size(); ++j) {
      auto view = dyn_cast<cir::GlobalViewAttr>(elements[j]);
      if (!view) {
        slots.push_back("");
        continue;
      }
      Operation *symbol = SymbolTable::lookupSymbolIn(module, view.getSymbol());
      if (auto function = dyn_cast_or_null<cir::FuncOp>(symbol))
        slots.push_back(function.getSymName().str());
      else
        slots.push_back("");
    }
    groups.push_back(std::move(slots));
  }
  return !groups.empty();
}

struct VirtualCallInfo {
  bool valid = false;
  std::string record;
  uint64_t slot = 0;
  std::string functionType;
};

/// Recognize the CIR shape of a virtual call:
///   get_virtual_fn(load(get_vptr(object)))[slot]
VirtualCallInfo getVirtualCallInfo(cir::CallOp call) {
  // A fallback left by a previous promotion must not be promoted again on the
  // post-inline re-index.
  if (call->hasAttr("cir.promotion_fallback"))
    return {};
  auto virtualFn =
      call.getIndirectCall().getDefiningOp<cir::VTableGetVirtualFnOp>();
  if (!virtualFn)
    return {};
  auto load = virtualFn.getVptr().getDefiningOp<cir::LoadOp>();
  if (!load)
    return {};
  auto getVptr = load.getAddr().getDefiningOp<cir::VTableGetVPtrOp>();
  if (!getVptr)
    return {};
  auto pointer = dyn_cast<cir::PointerType>(getVptr.getSrc().getType());
  if (!pointer)
    return {};
  auto record = dyn_cast<cir::RecordType>(pointer.getPointee());
  if (!record || !record.getName())
    return {};
  auto functionPointer =
      dyn_cast<cir::PointerType>(virtualFn.getResult().getType());
  if (!functionPointer)
    return {};
  auto functionType = dyn_cast<cir::FuncType>(functionPointer.getPointee());
  if (!functionType)
    return {};
  return {true, record.getName().str(), virtualFn.getIndex(),
          printType(functionType)};
}

bool isGlobalClassTrusted(cir::GlobalOp global, const GlobalFacts &facts) {
  return global.getConstant() || (cir::isLocalLinkage(global.getLinkage()) &&
                                  !facts.written && !facts.escaped);
}

/// Walk the uses of an address derived from `cir.get_global`. Loads and
/// stores through the address are direct memory accesses; element/member/
/// stride/cast derivations are followed. Anything else (a call argument, a
/// stored pointer value, a return) means the address escaped and an unknown
/// agent may write through it.
void inspectGlobalUses(Value value, GlobalFacts &facts,
                       llvm::SmallPtrSetImpl<Value> &visited) {
  if (!value || !visited.insert(value).second)
    return;

  for (OpOperand &use : value.getUses()) {
    Operation *user = use.getOwner();

    if (isa<cir::LifetimeStartOp, cir::LifetimeEndOp>(user))
      continue;

    if (auto load = dyn_cast<cir::LoadOp>(user)) {
      if (load.getAddr() == value && use.getOperandNumber() == 0)
        continue;
    } else if (auto store = dyn_cast<cir::StoreOp>(user)) {
      if (store.getAddr() == value && use.getOperandNumber() == 1) {
        facts.written = true;
        continue;
      }
    } else if (auto element = dyn_cast<cir::GetElementOp>(user)) {
      if (element.getBase() == value && use.getOperandNumber() == 0) {
        inspectGlobalUses(element.getResult(), facts, visited);
        continue;
      }
    } else if (auto member = dyn_cast<cir::GetMemberOp>(user)) {
      if (member.getAddr() == value && use.getOperandNumber() == 0) {
        inspectGlobalUses(member.getResult(), facts, visited);
        continue;
      }
    } else if (auto stride = dyn_cast<cir::PtrStrideOp>(user)) {
      if (stride.getBase() == value && use.getOperandNumber() == 0) {
        inspectGlobalUses(stride.getResult(), facts, visited);
        continue;
      }
    } else if (auto cast = dyn_cast<cir::CastOp>(user)) {
      if (cast.getSrc() == value && use.getOperandNumber() == 0) {
        inspectGlobalUses(cast.getResult(), facts, visited);
        continue;
      }
    }

    facts.escaped = true;
  }
}

std::map<std::string, GlobalFacts> computeGlobalFacts(ModuleOp module) {
  std::map<std::string, GlobalFacts> facts;
  for (cir::GlobalOp global : module.getOps<cir::GlobalOp>())
    facts[global.getSymName().str()];

  module.walk([&](cir::GetGlobalOp getGlobal) {
    Operation *symbol =
        SymbolTable::lookupSymbolIn(module, getGlobal.getName());
    auto global = dyn_cast_or_null<cir::GlobalOp>(symbol);
    if (!global)
      return;
    GlobalFacts &globalFacts = facts[global.getSymName().str()];
    llvm::SmallPtrSet<Value, 8> visited;
    inspectGlobalUses(getGlobal.getAddr(), globalFacts, visited);
  });

  // A global whose address is stored in another initializer can later be
  // loaded and written through; treat that address as escaped.
  for (cir::GlobalOp global : module.getOps<cir::GlobalOp>()) {
    std::optional<Attribute> initial = global.getInitialValue();
    if (!initial)
      continue;
    llvm::SmallPtrSet<Operation *, 4> functions;
    llvm::SmallPtrSet<Operation *, 4> globals;
    collectGlobalViewTargets(*initial, module, functions, globals);
    for (Operation *target : globals)
      if (auto targetGlobal = dyn_cast<cir::GlobalOp>(target))
        facts[targetGlobal.getSymName().str()].escaped = true;
  }

  return facts;
}

std::map<std::string, bool> computeGlobalTargetsExact(ModuleOp module) {
  std::map<std::string, bool> exact;
  for (cir::GlobalOp global : module.getOps<cir::GlobalOp>()) {
    std::optional<Attribute> initial = global.getInitialValue();
    exact[global.getSymName().str()] =
        initial &&
        initializerTargetsExact(global.getSymType(), *initial, module, nullptr);
  }
  return exact;
}

//===----------------------------------------------------------------------===//
// Type table
//===----------------------------------------------------------------------===//

/// Assigns a stable local ID (`t0`, `t1`, ...) to every type reachable from the
/// module's signatures, globals and allocas. Types are stored once; the rest of
/// the summary refers to them by ID, which keeps the schema compact even for
/// deeply nested C structs. IDs are local to one summary.
struct TypeTable {
  llvm::DenseMap<Type, unsigned> ids;
  llvm::SmallVector<Type, 64> types;

  unsigned add(Type type) {
    if (!type)
      return ~0u;
    auto it = ids.find(type);
    if (it != ids.end())
      return it->second;

    unsigned id = types.size();
    ids[type] = id;
    types.push_back(type);

    if (auto record = dyn_cast<cir::RecordType>(type)) {
      for (Type member : record.getMembers())
        add(member);
    } else if (auto array = dyn_cast<cir::ArrayType>(type)) {
      add(array.getElementType());
    } else if (auto function = dyn_cast<cir::FuncType>(type)) {
      for (Type input : function.getInputs())
        add(input);
      for (Type result : function.getReturnTypes())
        add(result);
    } else if (auto pointer = dyn_cast<cir::PointerType>(type)) {
      add(pointer.getPointee());
    }
    return id;
  }

  unsigned id(Type type) const {
    auto it = ids.find(type);
    return it == ids.end() ? ~0u : it->second;
  }
};

std::string typeIdString(const TypeTable &table, Type type) {
  unsigned id = table.id(type);
  if (id == ~0u)
    return {};
  return "t" + std::to_string(id);
}

/// A short human-readable form that references other types by ID. This is for
/// debugging only; the structural fields and IDs are the canonical schema.
std::string typeDisplay(Type type, const TypeTable &table) {
  if (!type)
    return {};

  if (auto record = dyn_cast<cir::RecordType>(type)) {
    if (StringAttr name = record.getName())
      return record.getKindAsStr() + " " + name.getValue().str();
    return record.getKindAsStr() + " <anonymous>";
  }
  if (auto array = dyn_cast<cir::ArrayType>(type))
    return "array<" + typeIdString(table, array.getElementType()) + ", " +
           std::to_string(array.getSize()) + ">";
  if (auto function = dyn_cast<cir::FuncType>(type)) {
    std::string text = "func(";
    for (unsigned i = 0; i < function.getInputs().size(); ++i) {
      if (i)
        text += ", ";
      text += typeIdString(table, function.getInputs()[i]);
    }
    text += ")->";
    for (unsigned i = 0; i < function.getReturnTypes().size(); ++i) {
      if (i)
        text += ", ";
      text += typeIdString(table, function.getReturnTypes()[i]);
    }
    return text;
  }
  if (auto pointer = dyn_cast<cir::PointerType>(type))
    return "ptr<" + typeIdString(table, pointer.getPointee()) + ">";
  if (auto integer = dyn_cast<cir::IntType>(type))
    return std::string(integer.isSigned() ? "s" : "u") +
           std::to_string(integer.getWidth()) + "i";
  if (isa<cir::BoolType>(type))
    return "bool";
  if (isa<cir::VoidType>(type))
    return "void";

  std::string spelling = printType(type);
  constexpr size_t kMaxDisplay = 160;
  if (spelling.size() > kMaxDisplay)
    spelling = spelling.substr(0, kMaxDisplay - 3) + "...";
  return spelling;
}

//===----------------------------------------------------------------------===//
// Global initializer scanning
//===----------------------------------------------------------------------===//

/// Collect the symbols referenced by `#cir.global_view` attributes nested in a
/// global initializer. This is how CIR represents function-pointer tables,
/// vtables and pointers to other globals.
void collectGlobalViewTargets(Attribute attr, ModuleOp module,
                              llvm::SmallPtrSetImpl<Operation *> &functions,
                              llvm::SmallPtrSetImpl<Operation *> &globals) {
  if (!attr)
    return;

  if (auto view = dyn_cast<cir::GlobalViewAttr>(attr)) {
    if (Operation *symbol =
            SymbolTable::lookupSymbolIn(module, view.getSymbol())) {
      if (isa<cir::FuncOp>(symbol))
        functions.insert(symbol);
      else if (isa<cir::GlobalOp>(symbol))
        globals.insert(symbol);
    }
    return;
  }

  if (auto array = dyn_cast<ArrayAttr>(attr)) {
    for (Attribute element : array)
      collectGlobalViewTargets(element, module, functions, globals);
    return;
  }
  if (auto array = dyn_cast<cir::ConstArrayAttr>(attr)) {
    if (auto elements = dyn_cast<ArrayAttr>(array.getElts()))
      collectGlobalViewTargets(elements, module, functions, globals);
    return;
  }
  if (auto vector = dyn_cast<cir::ConstVectorAttr>(attr)) {
    collectGlobalViewTargets(vector.getElts(), module, functions, globals);
    return;
  }
  if (auto record = dyn_cast<cir::ConstRecordAttr>(attr)) {
    collectGlobalViewTargets(record.getMembers(), module, functions, globals);
    return;
  }
}

//===----------------------------------------------------------------------===//
// Indirect-call target resolution
//===----------------------------------------------------------------------===//

/// Result of resolving one function-pointer value. `complete` means the
/// collected targets cover every function-pointer-typed slot the value can
/// select; `exact` additionally means the underlying storage cannot be
/// mutated after initialization (as far as this module can tell).
struct ResolutionStatus {
  bool complete = false;
  bool exact = false;
};

/// Resolve a function-pointer value to the functions it may target. Only the
/// shapes CIRGen currently emits for C are modeled:
///   - `cir.get_global @f` for the address of a function;
///   - `cir.load` from `cir.get_element` of a `cir.global` initialized with a
///     `#cir.const_array` of `#cir.global_view<@f>` entries;
///   - `cir.load` from a local `cir.alloca` slot, following stores into it;
///   - pointer casts.
/// Walk an address expression back to the `cir.get_global` it is based on.
/// Struct-member tables load through `get_element(get_member(@table))`, so
/// following member/element/cast/stride chains is required.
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

ResolutionStatus resolveFunctionPointerTargets(
    Value value, ModuleOp module, cir::FuncOp func,
    llvm::SmallPtrSetImpl<Operation *> &targets,
    llvm::SmallPtrSetImpl<Value> &visited,
    llvm::SmallVectorImpl<std::string> *globalSources,
    llvm::SmallVectorImpl<std::string> *functionSources,
    const std::map<std::string, GlobalFacts> &globalFacts, unsigned depth = 0) {
  if (!value || depth > 8 || !visited.insert(value).second)
    return {};

  if (auto getGlobal = value.getDefiningOp<cir::GetGlobalOp>()) {
    Operation *symbol =
        SymbolTable::lookupSymbolIn(module, getGlobal.getName());
    if (!symbol)
      return {};
    if (auto fn = dyn_cast<cir::FuncOp>(symbol)) {
      targets.insert(fn);
      if (functionSources)
        functionSources->push_back(fn.getSymName().str());
      return {true, true};
    }
    if (auto global = dyn_cast<cir::GlobalOp>(symbol))
      if (globalSources)
        globalSources->push_back(global.getSymName().str());
    return {};
  }

  if (auto cast = value.getDefiningOp<cir::CastOp>()) {
    return resolveFunctionPointerTargets(
        cast.getSrc(), module, func, targets, visited, globalSources,
        functionSources, globalFacts, depth + 1);
  }

  auto load = value.getDefiningOp<cir::LoadOp>();
  if (!load)
    return {};
  Value addr = load.getAddr();

  if (cir::GetGlobalOp getGlobal = getGlobalBase(addr)) {
    Operation *symbol =
        SymbolTable::lookupSymbolIn(module, getGlobal.getName());
    auto global = dyn_cast_or_null<cir::GlobalOp>(symbol);
    if (!global)
      return {};
    if (globalSources)
      globalSources->push_back(global.getSymName().str());

    std::optional<Attribute> initial = global.getInitialValue();
    if (!initial)
      return {};

    llvm::SmallPtrSet<Operation *, 4> resolvedFunctions;
    bool structural = initializerTargetsExact(global.getSymType(), *initial,
                                              module, &resolvedFunctions);
    for (Operation *target : resolvedFunctions) {
      targets.insert(target);
      if (auto fn = dyn_cast<cir::FuncOp>(target))
        if (functionSources)
          functionSources->push_back(fn.getSymName().str());
    }

    auto factIt = globalFacts.find(global.getSymName().str());
    bool trusted = factIt != globalFacts.end() &&
                   isGlobalClassTrusted(global, factIt->second);
    bool complete = structural && !resolvedFunctions.empty();
    return {complete, complete && trusted};
  }

  if (addr.getDefiningOp<cir::AllocaOp>()) {
    bool complete = true;
    bool exact = true;
    bool sawStore = false;
    for (OpOperand &use : addr.getUses()) {
      Operation *user = use.getOwner();
      if (isa<cir::LifetimeStartOp, cir::LifetimeEndOp>(user))
        continue;
      if (auto store = dyn_cast<cir::StoreOp>(user)) {
        if (store.getAddr() != addr || use.getOperandNumber() != 1) {
          complete = false;
          exact = false;
          continue;
        }
        sawStore = true;
        llvm::SmallPtrSet<Value, 8> childVisited;
        for (Value visitedValue : visited)
          childVisited.insert(visitedValue);
        ResolutionStatus status = resolveFunctionPointerTargets(
            store.getValue(), module, func, targets, childVisited,
            globalSources, functionSources, globalFacts, depth + 1);
        complete &= status.complete;
        exact &= status.exact;
        continue;
      }
      if (auto loadUser = dyn_cast<cir::LoadOp>(user)) {
        if (loadUser.getAddr() == addr && use.getOperandNumber() == 0)
          continue;
      }
      complete = false;
      exact = false;
    }
    if (!sawStore) {
      complete = false;
      exact = false;
    }
    return {complete, complete && exact};
  }

  return {};
}

//===----------------------------------------------------------------------===//
// Summary data
//===----------------------------------------------------------------------===//

struct FunctionStats {
  unsigned ops = 0;
  unsigned loops = 0;
  unsigned ifs = 0;
  unsigned allocas = 0;
  unsigned loads = 0;
  unsigned stores = 0;
  unsigned directCalls = 0;
  unsigned indirectCalls = 0;
  unsigned unresolvedIndirectCalls = 0;
  unsigned externalCalls = 0;
  bool usesLocalState = false;
  bool usesTLS = false;
  bool usesGuardedStatic = false;
  bool usesEH = false;
  bool usesVarArgs = false;
  std::string bodyFingerprint;
  // Local functions imported into the same clone closure. Their state facts
  // propagate to this function so importing a caller cannot silently
  // duplicate state owned by a local callee.
  llvm::SmallVector<std::string, 4> localDependencies;
};

struct DirectEdge {
  std::string caller;
  std::string callee;
  std::string kind;
};

struct IndirectEdge {
  std::string caller;
  std::string loc;
  unsigned callId = 0;
  llvm::SmallVector<std::string, 4> targets;
  llvm::SmallVector<std::string, 2> globalSources;
  llvm::SmallVector<std::string, 2> functionSources;
  bool resolved = false;
  bool targetsComplete = false;
  bool targetsExact = false;
  bool isVirtual = false;
  std::string virtualRecord;
  uint64_t virtualSlot = 0;
  std::string virtualFunctionType;
};

struct Summary {
  std::map<std::string, FunctionStats> functionStats;
  std::vector<DirectEdge> directEdges;
  std::vector<IndirectEdge> indirectEdges;
  std::map<std::string, llvm::SmallVector<std::string, 4>> globalFunctions;
  std::map<std::string, llvm::SmallVector<std::string, 4>> globalGlobals;
  std::map<std::string, GlobalFacts> globalFacts;
  std::map<std::string, bool> globalTargetsExact;
  llvm::SmallPtrSet<Operation *, 16> addressTakenFunctions;
  llvm::SmallPtrSet<Operation *, 16> addressTakenGlobals;
  TypeTable types;
};

void sortAndUnique(llvm::SmallVectorImpl<std::string> &values) {
  llvm::sort(values);
  values.erase(std::unique(values.begin(), values.end()), values.end());
}

void analyzeFunction(cir::FuncOp func, ModuleOp module, Summary &summary,
                     const std::map<std::string, GlobalSafety> &globalSafety) {
  std::string name = func.getSymName().str();
  FunctionStats stats;
  if (func.isDeclaration()) {
    summary.functionStats.emplace(name, stats);
    return;
  }

  if (func.getFunctionType().isVarArg())
    stats.usesVarArgs = true;

  auto addLocalDependency = [&](cir::FuncOp dependency) {
    if (dependency.isDeclaration() ||
        !cir::isLocalLinkage(dependency.getLinkage()))
      return;
    stats.localDependencies.push_back(dependency.getSymName().str());
  };

  func.walk([&](Operation *op) {
    ++stats.ops;
    if (isa<cir::ForOp, cir::WhileOp, cir::DoWhileOp>(op))
      ++stats.loops;
    if (isa<cir::IfOp>(op))
      ++stats.ifs;
    if (isa<cir::AllocaOp>(op))
      ++stats.allocas;
    if (isa<cir::LoadOp>(op))
      ++stats.loads;
    if (isa<cir::StoreOp>(op))
      ++stats.stores;
    if (operationUsesEH(op->getName().getStringRef()))
      stats.usesEH = true;
    if (operationUsesVarArgs(op->getName().getStringRef()))
      stats.usesVarArgs = true;

    if (auto getGlobal = dyn_cast<cir::GetGlobalOp>(op)) {
      if (getGlobal.getTls())
        stats.usesTLS = true;
      if (getGlobal.getStaticLocal())
        stats.usesGuardedStatic = true;
      Operation *symbol =
          SymbolTable::lookupSymbolIn(module, getGlobal.getName());
      if (auto global = dyn_cast_or_null<cir::GlobalOp>(symbol)) {
        auto safety = globalSafety.find(global.getSymName().str());
        if (safety != globalSafety.end()) {
          const GlobalSafety &facts = safety->second;
          if (facts.tls)
            stats.usesTLS = true;
          if (facts.guarded)
            stats.usesGuardedStatic = true;
          if (facts.local && !facts.constant &&
              (facts.written || facts.escaped))
            stats.usesLocalState = true;
        }
      } else if (auto dependency = dyn_cast_or_null<cir::FuncOp>(symbol)) {
        addLocalDependency(dependency);
      }
    }

    auto call = dyn_cast<cir::CallOp>(op);
    if (!call)
      return;

    if (call.isIndirect()) {
      ++stats.indirectCalls;
      llvm::SmallPtrSet<Operation *, 4> targets;
      llvm::SmallPtrSet<Value, 8> visited;
      llvm::SmallVector<std::string, 2> globalSources;
      llvm::SmallVector<std::string, 2> functionSources;
      ResolutionStatus status = resolveFunctionPointerTargets(
          call.getIndirectCall(), module, func, targets, visited,
          &globalSources, &functionSources, summary.globalFacts);
      IndirectEdge edge;
      edge.caller = name;
      edge.loc = printLocation(call.getLoc());
      edge.callId = stats.indirectCalls;
      VirtualCallInfo virtualInfo = getVirtualCallInfo(call);
      if (virtualInfo.valid) {
        edge.isVirtual = true;
        edge.virtualRecord = virtualInfo.record;
        edge.virtualSlot = virtualInfo.slot;
        edge.virtualFunctionType = virtualInfo.functionType;
      }
      edge.resolved = !targets.empty();
      edge.targetsComplete = status.complete && edge.resolved;
      edge.targetsExact = status.exact && edge.targetsComplete;
      if (targets.empty())
        ++stats.unresolvedIndirectCalls;
      for (Operation *target : targets)
        if (auto fn = dyn_cast<cir::FuncOp>(target)) {
          edge.targets.push_back(fn.getSymName().str());
          addLocalDependency(fn);
        }
      sortAndUnique(edge.targets);
      sortAndUnique(globalSources);
      sortAndUnique(functionSources);
      edge.globalSources = std::move(globalSources);
      edge.functionSources = std::move(functionSources);
      summary.indirectEdges.push_back(std::move(edge));
      return;
    }

    ++stats.directCalls;
    std::optional<StringRef> callee = call.getCallee();
    if (!callee)
      return;
    Operation *symbol = SymbolTable::lookupSymbolIn(module, *callee);
    auto fn = dyn_cast_or_null<cir::FuncOp>(symbol);
    std::string kind = "unknown";
    if (fn) {
      kind = fn.isDeclaration() ? "declaration" : "defined";
      addLocalDependency(fn);
    }
    if (!fn || fn.isDeclaration())
      ++stats.externalCalls;
    summary.directEdges.push_back({name, callee->str(), std::move(kind)});
  });

  sortAndUnique(stats.localDependencies);
  stats.bodyFingerprint = functionBodyFingerprint(func);
  summary.functionStats.emplace(name, stats);
}

/// Propagate state facts through local-linkage dependencies. Import clones
/// local callees into the same closure, so a caller inherits the state risks
/// of everything it can reach without leaving the source module.
void propagateLocalStateFacts(Summary &summary) {
  bool changed = true;
  while (changed) {
    changed = false;
    for (auto &entry : summary.functionStats) {
      FunctionStats &stats = entry.second;
      for (const std::string &dependency : stats.localDependencies) {
        auto it = summary.functionStats.find(dependency);
        if (it == summary.functionStats.end())
          continue;
        const FunctionStats &callee = it->second;
        if (callee.usesLocalState && !stats.usesLocalState) {
          stats.usesLocalState = true;
          changed = true;
        }
        if (callee.usesTLS && !stats.usesTLS) {
          stats.usesTLS = true;
          changed = true;
        }
        if (callee.usesGuardedStatic && !stats.usesGuardedStatic) {
          stats.usesGuardedStatic = true;
          changed = true;
        }
        if (callee.usesEH && !stats.usesEH) {
          stats.usesEH = true;
          changed = true;
        }
        if (callee.usesVarArgs && !stats.usesVarArgs) {
          stats.usesVarArgs = true;
          changed = true;
        }
      }
    }
  }
}

void writeTypeFields(llvm::json::OStream &j, Type type,
                     const TypeTable &typeTable, ModuleOp module) {
  j.attribute("id", typeIdString(typeTable, type));
  j.attribute("display", typeDisplay(type, typeTable));

  if (auto record = dyn_cast<cir::RecordType>(type)) {
    j.attribute("kind", record.getKindAsStr());
    StringAttr recordName = record.getName();
    j.attribute("name",
                recordName ? recordName.getValue() : StringRef("<anonymous>"));
    j.attribute("incomplete", record.isIncomplete());
    j.attribute("packed", record.getPacked());
    j.attribute("padded", record.getPadded());
    j.attribute("is_class", record.isClass());
    j.attributeArray("members", [&] {
      for (Type member : record.getMembers())
        j.value(typeIdString(typeTable, member));
    });
    j.attributeArray("member_kinds", [&] {
      for (cir::RecordMemberKind kind : record.getMemberKinds())
        j.value(cir::stringifyRecordMemberKind(kind));
    });
    if (recordName) {
      if (auto layout = cir::tryGetRecordLayout(module, recordName)) {
        j.attributeObject("layout", [&] {
          j.attribute("arg_passing_kind",
                      cir::stringifyArgPassingKind(layout.getArgPassingKind()));
          j.attribute("has_trivial_dtor", layout.getHasTrivialDtor());
          j.attribute("record_align", layout.getRecordAlign());
          j.attribute("unadjusted_align", layout.getUnadjustedAlign());
          j.attribute("transparent_union", layout.getTransparentUnion());
          j.attribute("flexible_array_member", layout.getFlexibleArrayMember());
        });
      }
    }
    return;
  }

  if (auto array = dyn_cast<cir::ArrayType>(type)) {
    j.attribute("kind", "array");
    j.attribute("element", typeIdString(typeTable, array.getElementType()));
    j.attribute("size", array.getSize());
    return;
  }

  if (auto function = dyn_cast<cir::FuncType>(type)) {
    j.attribute("kind", "function");
    j.attributeArray("inputs", [&] {
      for (Type input : function.getInputs())
        j.value(typeIdString(typeTable, input));
    });
    j.attributeArray("returns", [&] {
      for (Type result : function.getReturnTypes())
        j.value(typeIdString(typeTable, result));
    });
    j.attribute("vararg", function.isVarArg());
    return;
  }

  if (auto pointer = dyn_cast<cir::PointerType>(type)) {
    j.attribute("kind", "pointer");
    j.attribute("pointee", typeIdString(typeTable, pointer.getPointee()));
    return;
  }

  if (auto integer = dyn_cast<cir::IntType>(type)) {
    j.attribute("kind", "integer");
    j.attribute("width", integer.getWidth());
    j.attribute("signed", integer.isSigned());
    return;
  }

  if (isa<cir::BoolType>(type)) {
    j.attribute("kind", "bool");
    return;
  }
  if (isa<cir::VoidType>(type)) {
    j.attribute("kind", "void");
    return;
  }
  j.attribute("kind", "other");
}

void writeAttributes(llvm::json::OStream &j, StringRef name, ArrayAttr attrs,
                     unsigned count) {
  j.attributeArray(name, [&] {
    for (unsigned i = 0; i < count; ++i) {
      j.object([&] {
        if (!attrs || i >= attrs.size())
          return;
        auto dict = dyn_cast<DictionaryAttr>(attrs[i]);
        if (!dict)
          return;
        for (NamedAttribute attr : dict)
          j.attribute(attr.getName().strref(), printAttr(attr.getValue()));
      });
    }
  });
}

void writeFunction(llvm::json::OStream &j, cir::FuncOp func,
                   const FunctionStats &stats, const Summary &summary,
                   const TypeTable &typeTable) {
  j.object([&] {
    j.attribute("name", func.getSymName());
    j.attribute("is_declaration", func.isDeclaration());
    j.attribute("type", printType(func.getFunctionType()));
    j.attribute("linkage", cir::stringifyGlobalLinkageKind(func.getLinkage()));
    j.attribute("visibility",
                cir::stringifyVisibilityKind(func.getGlobalVisibility()));
    if (StringAttr comdat = func.getComdatAttr())
      j.attribute("comdat", comdat.getValue());
    if (std::optional<StringRef> aliasee = func.getAliasee())
      j.attribute("aliasee", *aliasee);
    if (std::optional<StringRef> visibility = func.getSymVisibility())
      j.attribute("sym_visibility", *visibility);
    j.attribute("calling_conv",
                cir::stringifyCallingConv(func.getCallingConv()));
    if (std::optional<cir::InlineKind> kind = func.getInlineKind())
      j.attribute("inline_kind", cir::stringifyInlineKind(*kind));
    j.attribute("loc", printLocation(func.getLoc()));
    j.attribute("address_taken",
                summary.addressTakenFunctions.count(func.getOperation()) != 0);

    cir::FuncType functionType = func.getFunctionType();
    j.attributeObject("signature", [&] {
      j.attributeArray("inputs", [&] {
        for (Type input : functionType.getInputs())
          j.value(typeIdString(typeTable, input));
      });
      j.attributeArray("returns", [&] {
        for (Type result : functionType.getReturnTypes())
          j.value(typeIdString(typeTable, result));
      });
      j.attribute("vararg", functionType.isVarArg());
    });

    ArrayAttr argAttrs = func.getArgAttrs().value_or(ArrayAttr());
    ArrayAttr resAttrs = func.getResAttrs().value_or(ArrayAttr());
    writeAttributes(j, "arg_attrs", argAttrs,
                    static_cast<unsigned>(functionType.getInputs().size()));
    writeAttributes(
        j, "res_attrs", resAttrs,
        static_cast<unsigned>(functionType.getReturnTypes().size()));

    j.attribute("ops", stats.ops);
    j.attribute("loops", stats.loops);
    j.attribute("ifs", stats.ifs);
    j.attribute("allocas", stats.allocas);
    j.attribute("loads", stats.loads);
    j.attribute("stores", stats.stores);
    j.attribute("direct_calls", stats.directCalls);
    j.attribute("indirect_calls", stats.indirectCalls);
    j.attribute("unresolved_indirect_calls", stats.unresolvedIndirectCalls);
    j.attribute("external_calls", stats.externalCalls);
    j.attribute("uses_local_state", stats.usesLocalState);
    j.attribute("uses_tls", stats.usesTLS);
    j.attribute("uses_guarded_static", stats.usesGuardedStatic);
    j.attribute("uses_eh", stats.usesEH);
    j.attribute("uses_varargs", stats.usesVarArgs);
    if (!stats.bodyFingerprint.empty())
      j.attribute("body_fingerprint", stats.bodyFingerprint);
  });
}

void writeGlobal(llvm::json::OStream &j, cir::GlobalOp global,
                 const Summary &summary, const TypeTable &typeTable) {
  std::string name = global.getSymName().str();
  std::optional<Attribute> initial = global.getInitialValue();
  ModuleOp module = global->getParentOfType<ModuleOp>();

  j.object([&] {
    j.attribute("name", name);
    j.attribute("type", typeIdString(typeTable, global.getSymType()));
    j.attribute("linkage",
                cir::stringifyGlobalLinkageKind(global.getLinkage()));
    j.attribute("visibility",
                cir::stringifyVisibilityKind(global.getGlobalVisibility()));
    if (StringAttr comdat = global.getComdatAttr())
      j.attribute("comdat", comdat.getValue());
    if (std::optional<StringRef> aliasee = global.getAliasee())
      j.attribute("aliasee", *aliasee);
    if (std::optional<StringRef> visibility = global.getSymVisibility())
      j.attribute("sym_visibility", *visibility);
    j.attribute("constant", global.getConstant());
    j.attribute("is_tls", global.getTlsModel().has_value());
    j.attribute("has_dynamic_init_guard",
                global.getDynamicInitGuard().has_value());
    j.attribute("has_initializer", initial.has_value());
    j.attribute("is_declaration", global.isDeclarationForLinker());
    j.attribute("initializer_kind", initializerKind(initial.value_or(nullptr)));
    j.attribute("address_taken",
                summary.addressTakenGlobals.count(global.getOperation()) != 0);

    auto factIt = summary.globalFacts.find(name);
    GlobalFacts facts =
        factIt == summary.globalFacts.end() ? GlobalFacts() : factIt->second;
    auto exactIt = summary.globalTargetsExact.find(name);
    j.attribute("written", facts.written);
    j.attribute("escaped", facts.escaped);
    j.attribute("function_targets_exact",
                exactIt != summary.globalTargetsExact.end() && exactIt->second);

    auto functionIt = summary.globalFunctions.find(name);
    j.attributeArray("function_targets", [&] {
      if (functionIt != summary.globalFunctions.end())
        for (const std::string &target : functionIt->second)
          j.value(target);
    });
    auto globalIt = summary.globalGlobals.find(name);
    j.attributeArray("global_targets", [&] {
      if (globalIt != summary.globalGlobals.end())
        for (const std::string &target : globalIt->second)
          j.value(target);
    });

    // An exact array table can also drive index-based devirtualization: the
    // slot order maps the runtime element index to a concrete callee.
    if (initial && exactIt != summary.globalTargetsExact.end() &&
        exactIt->second) {
      llvm::SmallVector<std::string, 8> orderedTargets;
      if (initializerTargetsInOrder(global.getSymType(), *initial, module,
                                    orderedTargets)) {
        j.attributeArray("function_target_order", [&] {
          for (const std::string &target : orderedTargets)
            j.value(target);
        });
      }
    }

    // vtables use a dedicated initializer attribute; record each address
    // point's function slots so the index can resolve virtual calls.
    if (initial) {
      llvm::SmallVector<llvm::SmallVector<std::string, 8>, 2> vtableGroups;
      if (collectVTableSlots(*initial, module, vtableGroups)) {
        j.attributeArray("vtable_slots", [&] {
          for (const auto &group : vtableGroups) {
            j.array([&] {
              for (const std::string &slot : group)
                j.value(slot);
            });
          }
        });
      }
    }
  });
}

struct CIREmitSummaryPass : impl::CIREmitSummaryBase<CIREmitSummaryPass> {
  void runOnOperation() override;
};

} // namespace

void CIREmitSummaryPass::runOnOperation() {
  ModuleOp module = getOperation();
  Summary summary;

  // 0. Soundness facts: which globals are written or escape, and whether
  //    their initializers fully describe their function-pointer slots.
  summary.globalFacts = computeGlobalFacts(module);
  summary.globalTargetsExact = computeGlobalTargetsExact(module);

  std::map<std::string, GlobalSafety> globalSafety;
  for (cir::GlobalOp global : module.getOps<cir::GlobalOp>()) {
    std::string name = global.getSymName().str();
    const GlobalFacts &facts = summary.globalFacts[name];
    GlobalSafety safety;
    safety.local = cir::isLocalLinkage(global.getLinkage());
    safety.constant = global.getConstant();
    safety.written = facts.written;
    safety.escaped = facts.escaped;
    safety.tls = global.getTlsModel().has_value();
    safety.guarded = global.getDynamicInitGuard().has_value();
    globalSafety[name] = safety;
  }

  // 1. Address-taken symbols and global initializer targets.
  module.walk([&](cir::GetGlobalOp getGlobal) {
    if (Operation *symbol =
            SymbolTable::lookupSymbolIn(module, getGlobal.getName())) {
      if (isa<cir::FuncOp>(symbol))
        summary.addressTakenFunctions.insert(symbol);
      else if (isa<cir::GlobalOp>(symbol))
        summary.addressTakenGlobals.insert(symbol);
    }
  });

  llvm::SmallVector<cir::GlobalOp, 16> globals;
  for (cir::GlobalOp global : module.getOps<cir::GlobalOp>())
    globals.push_back(global);
  llvm::sort(globals, [](cir::GlobalOp a, cir::GlobalOp b) {
    return a.getSymName() < b.getSymName();
  });

  for (cir::GlobalOp global : globals) {
    std::string name = global.getSymName().str();
    summary.types.add(global.getSymType());

    std::optional<Attribute> initial = global.getInitialValue();
    if (!initial)
      continue;

    llvm::SmallPtrSet<Operation *, 4> functions;
    llvm::SmallPtrSet<Operation *, 4> globalTargets;
    collectGlobalViewTargets(*initial, module, functions, globalTargets);

    llvm::SmallVector<std::string, 4> functionNames;
    for (Operation *target : functions) {
      summary.addressTakenFunctions.insert(target);
      if (auto fn = dyn_cast<cir::FuncOp>(target))
        functionNames.push_back(fn.getSymName().str());
    }
    sortAndUnique(functionNames);
    if (!functionNames.empty())
      summary.globalFunctions.emplace(name, std::move(functionNames));

    llvm::SmallVector<std::string, 4> globalNames;
    for (Operation *target : globalTargets) {
      summary.addressTakenGlobals.insert(target);
      if (auto targetGlobal = dyn_cast<cir::GlobalOp>(target))
        globalNames.push_back(targetGlobal.getSymName().str());
    }
    sortAndUnique(globalNames);
    if (!globalNames.empty())
      summary.globalGlobals.emplace(name, std::move(globalNames));
  }

  // 2. Functions, call graph and type collection.
  llvm::SmallVector<cir::FuncOp, 32> functions;
  for (cir::FuncOp func : module.getOps<cir::FuncOp>())
    functions.push_back(func);
  llvm::sort(functions, [](cir::FuncOp a, cir::FuncOp b) {
    return a.getSymName() < b.getSymName();
  });

  for (cir::FuncOp func : functions) {
    summary.types.add(func.getFunctionType());
    func.walk([&](cir::AllocaOp alloca) {
      summary.types.add(alloca.getResult().getType());
    });
    analyzeFunction(func, module, summary, globalSafety);
  }
  propagateLocalStateFacts(summary);

  // 3. Deterministic call graph.
  llvm::sort(summary.directEdges, [](const DirectEdge &a, const DirectEdge &b) {
    return std::tie(a.caller, a.callee, a.kind) <
           std::tie(b.caller, b.callee, b.kind);
  });
  summary.directEdges.erase(
      std::unique(summary.directEdges.begin(), summary.directEdges.end(),
                  [](const DirectEdge &a, const DirectEdge &b) {
                    return a.caller == b.caller && a.callee == b.callee &&
                           a.kind == b.kind;
                  }),
      summary.directEdges.end());

  llvm::sort(summary.indirectEdges,
             [](const IndirectEdge &a, const IndirectEdge &b) {
               if (a.caller != b.caller)
                 return a.caller < b.caller;
               if (a.loc != b.loc)
                 return a.loc < b.loc;
               return a.targets < b.targets;
             });

  // 4. Emit the versioned JSON.
  std::string json;
  llvm::raw_string_ostream os(json);
  llvm::json::OStream j(os, 2);
  j.object([&] {
    j.attribute("schema", "cir-summary");
    j.attribute("schema_version", kSchemaVersion);
    j.attribute("producer", "cir-emit-summary");
    j.attribute("producer_version", clang::getClangFullVersion());
    j.attribute("module", moduleName(module));
    j.attribute("triple", stringAttr(module.getOperation(),
                                     CIRDialect::getTripleAttrName()));
    j.attribute("target_abi", stringAttr(module.getOperation(),
                                         CIRDialect::getTargetABIAttrName()));
    j.attribute("language", printAttr(module->getAttr(
                                CIRDialect::getSourceLanguageAttrName())));
    if (std::optional<int64_t> width = intAttr(
            module.getOperation(), CIRDialect::getSizeTypeWidthAttrName()))
      j.attribute("size_type_width", static_cast<uint64_t>(*width));
    if (std::optional<int64_t> width = intAttr(
            module.getOperation(), CIRDialect::getIntTypeWidthAttrName()))
      j.attribute("int_type_width", static_cast<uint64_t>(*width));

    j.attributeArray("functions", [&] {
      for (cir::FuncOp func : functions) {
        auto it = summary.functionStats.find(func.getSymName().str());
        FunctionStats empty;
        writeFunction(j, func,
                      it == summary.functionStats.end() ? empty : it->second,
                      summary, summary.types);
      }
    });

    j.attributeArray("globals", [&] {
      for (cir::GlobalOp global : globals)
        writeGlobal(j, global, summary, summary.types);
    });

    j.attributeArray("types", [&] {
      for (Type type : summary.types.types)
        j.object([&] { writeTypeFields(j, type, summary.types, module); });
    });

    j.attributeObject("call_graph", [&] {
      j.attributeArray("direct", [&] {
        for (const DirectEdge &edge : summary.directEdges) {
          j.object([&] {
            j.attribute("caller", edge.caller);
            j.attribute("callee", edge.callee);
            j.attribute("kind", edge.kind);
          });
        }
      });
      j.attributeArray("indirect", [&] {
        for (const IndirectEdge &edge : summary.indirectEdges) {
          j.object([&] {
            j.attribute("caller", edge.caller);
            j.attribute("loc", edge.loc);
            j.attribute("call_id", edge.callId);
            j.attribute("resolved", edge.resolved);
            j.attribute("targets_complete", edge.targetsComplete);
            j.attribute("targets_exact", edge.targetsExact);
            if (edge.isVirtual) {
              j.attribute("virtual", true);
              j.attribute("virtual_record", edge.virtualRecord);
              j.attribute("virtual_slot", edge.virtualSlot);
              j.attribute("virtual_fn_type", edge.virtualFunctionType);
            }
            j.attributeArray("targets", [&] {
              for (const std::string &target : edge.targets)
                j.value(target);
            });
            j.attributeArray("global_sources", [&] {
              for (const std::string &source : edge.globalSources)
                j.value(source);
            });
            j.attributeArray("function_sources", [&] {
              for (const std::string &source : edge.functionSources)
                j.value(source);
            });
          });
        }
      });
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

std::unique_ptr<Pass> mlir::createCIREmitSummaryPass() {
  return std::make_unique<CIREmitSummaryPass>();
}
