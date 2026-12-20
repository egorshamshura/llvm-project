//===- cir-lto-index.cpp - Build a cross-module CIR summary index ---------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// Reads one `cir-summary` JSON file per translation unit, builds a
// cross-module symbol table and call graph, resolves indirect calls whose
// targets live in another summary, and emits a per-module optimization plan.
//
// This is the link-time half of the ThinLTO-like pipeline. The CIR summaries
// carry information LLVM IR has already lowered away, most importantly typed
// function-pointer tables (`function_targets`) and the global/local sources of
// indirect calls.
//
//===----------------------------------------------------------------------===//

#include "clang/Basic/Version.h"
#include "llvm/Support/CommandLine.h"
#include "llvm/Support/Error.h"
#include "llvm/Support/FileSystem.h"
#include "llvm/Support/JSON.h"
#include "llvm/Support/MemoryBuffer.h"
#include "llvm/Support/Path.h"
#include "llvm/Support/raw_ostream.h"

#include <algorithm>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <tuple>
#include <vector>

using namespace llvm;

static cl::opt<std::string>
    Output("o", cl::desc("Write the index to this file (default: stdout)"),
           cl::value_desc("filename"), cl::init(""));

static cl::opt<unsigned> InlineThreshold(
    "inline-threshold",
    cl::desc("Maximum operation count for a cross-module inline candidate"),
    cl::init(500));

static cl::opt<unsigned> HotInlineThreshold(
    "hot-inline-threshold",
    cl::desc("With --profile, allow hot functions up to this operation count, "
             "even above --inline-threshold"),
    cl::init(0));

static cl::opt<unsigned> HotClosureBudget(
    "hot-closure-budget",
    cl::desc("With --hot-inline-threshold, maximum local closure size for a "
             "hot function"),
    cl::init(1000));

static cl::opt<unsigned> ImportBudget(
    "import-budget",
    cl::desc("Total operation budget for functions imported into one module"),
    cl::init(5000));

static cl::opt<std::string> ImportMode(
    "import-mode",
    cl::desc("Import profitability model: 'all' accepts every candidate that "
             "fits the size/hotness cutoffs; 'profit' also requires a small "
             "local closure, and with --profile a minimum call count"),
    cl::init("all"));

static cl::opt<unsigned> ImportMaxClosureOps(
    "import-max-closure-ops",
    cl::desc("In profit mode, maximum local closure size for an import root"),
    cl::init(200));

static cl::opt<unsigned> ImportMinCalls(
    "import-min-calls",
    cl::desc("In profit mode with --profile, minimum call count for an import "
             "root"),
    cl::init(1000));

static cl::opt<bool> PromoteVirtual(
    "promote-virtual",
    cl::desc("Emit guarded promotion plans for virtual calls whose complete "
             "closed-world target set fits --max-promotion-targets"),
    cl::init(false));

static cl::opt<unsigned> MaxPromotionTargets(
    "max-promotion-targets",
    cl::desc("Maximum number of closed-world virtual call targets to promote"),
    cl::init(1));

static cl::opt<bool> AllowMultipleDefinitions(
    "allow-multiple-definitions",
    cl::desc("Do not fail on multiple strong definitions of a symbol"),
    cl::init(false));

static cl::opt<std::string>
    ProfilePath("profile",
                cl::desc("JSON profile with per-function call counts: "
                         "{\"functions\": {\"name\": count}}"),
                cl::value_desc("filename"), cl::init(""));

static cl::list<std::string> Inputs(cl::Positional, cl::OneOrMore,
                                    cl::desc("<summary files>"));

namespace {

//===----------------------------------------------------------------------===//
// Summary model
//===----------------------------------------------------------------------===//

struct FunctionInfo {
  std::string name;
  std::string type;
  std::string linkage;
  std::string visibility = "default";
  std::string symVisibility;
  std::string aliasee;
  std::string comdat;
  bool hasComdat = false;
  bool isDeclaration = false;
  bool addressTaken = false;
  bool usesLocalState = false;
  bool usesTLS = false;
  bool usesGuardedStatic = false;
  bool usesEH = false;
  bool usesVarArgs = false;
  bool noInline = false;
  std::string bodyFingerprint;
  unsigned ops = 0;
  unsigned loops = 0;
};

struct GlobalInfo {
  std::string name;
  std::string linkage;
  std::string visibility = "default";
  std::string symVisibility;
  std::string aliasee;
  std::string comdat;
  bool hasComdat = false;
  bool constant = false;
  bool isTLS = false;
  bool hasDynamicInitGuard = false;
  bool hasInitializer = false;
  bool isDeclaration = false;
  bool addressTaken = false;
  bool written = false;
  bool escaped = false;
  bool functionTargetsExact = false;
  std::vector<std::string> functionTargets;
  // For an exact array-of-function-pointers initializer, targets in slot
  // order. Empty for other initializer shapes.
  std::vector<std::string> functionTargetOrder;
  // C++ vtable groups: each group starts at its address point. Empty slots
  // are non-function entries (offsets, RTTI, null).
  std::vector<std::vector<std::string>> vtableSlots;
};

struct IndirectCall {
  std::string caller;
  std::string loc;
  unsigned callId = 0;
  bool resolved = false;
  bool targetsComplete = false;
  bool targetsExact = false;
  std::vector<std::string> targets;
  std::vector<std::string> globalSources;
  std::vector<std::string> functionSources;
  bool isVirtual = false;
  std::string virtualRecord;
  uint64_t virtualSlot = 0;
  std::string virtualFunctionType;
};

struct DirectCall {
  std::string caller;
  std::string callee;
  std::string kind;
};

struct ModuleInfo {
  std::string path;
  std::string id;
  std::string module;
  std::string triple;
  std::string targetABI;
  std::string language;
  int64_t sizeTypeWidth = 0;
  int64_t intTypeWidth = 0;
  std::map<std::string, std::string> recordLayouts;
  std::vector<FunctionInfo> functions;
  std::vector<GlobalInfo> globals;
  std::vector<DirectCall> directCalls;
  std::vector<IndirectCall> indirectCalls;
};

//===----------------------------------------------------------------------===//
// JSON parsing helpers
//===----------------------------------------------------------------------===//

std::string getString(const json::Object &object, StringRef key,
                      StringRef fallback = "") {
  if (std::optional<StringRef> value = object.getString(key))
    return value->str();
  return fallback.str();
}

bool getBool(const json::Object &object, StringRef key, bool fallback = false) {
  if (std::optional<bool> value = object.getBoolean(key))
    return *value;
  return fallback;
}

unsigned getUInt(const json::Object &object, StringRef key,
                 unsigned fallback = 0) {
  if (std::optional<int64_t> value = object.getInteger(key))
    return static_cast<unsigned>(*value);
  return fallback;
}

std::vector<std::string> getStringArray(const json::Object &object,
                                        StringRef key) {
  std::vector<std::string> result;
  if (const json::Array *array = object.getArray(key))
    for (const json::Value &value : *array)
      if (std::optional<StringRef> string = value.getAsString())
        result.push_back(string->str());
  return result;
}

std::vector<std::vector<std::string>>
getNestedStringArray(const json::Object &object, StringRef key) {
  std::vector<std::vector<std::string>> result;
  if (const json::Array *groups = object.getArray(key))
    for (const json::Value &groupValue : *groups)
      if (const json::Array *group = groupValue.getAsArray()) {
        std::vector<std::string> slots;
        for (const json::Value &value : *group)
          if (std::optional<StringRef> string = value.getAsString())
            slots.push_back(string->str());
        result.push_back(std::move(slots));
      }
  return result;
}

std::string labelForPath(StringRef path) {
  StringRef base = llvm::sys::path::filename(path);
  for (StringRef suffix : {StringRef(".summary.json"), StringRef(".json"),
                           StringRef(".cir"), StringRef(".c")}) {
    if (base.ends_with(suffix))
      return base.drop_back(suffix.size()).str();
  }
  return base.str();
}

std::string scalarToString(const json::Value &value) {
  if (std::optional<StringRef> string = value.getAsString())
    return string->str();
  if (std::optional<bool> boolean = value.getAsBoolean())
    return *boolean ? "true" : "false";
  if (std::optional<int64_t> integer = value.getAsInteger())
    return std::to_string(*integer);
  if (std::optional<double> number = value.getAsNumber())
    return std::to_string(*number);
  return "";
}

std::string recordSignature(const json::Object &object) {
  std::string signature = getString(object, "kind");
  signature += "|packed=";
  signature += getBool(object, "packed") ? "1" : "0";
  signature += "|padded=";
  signature += getBool(object, "padded") ? "1" : "0";
  signature += "|incomplete=";
  signature += getBool(object, "incomplete") ? "1" : "0";
  signature += "|class=";
  signature += getBool(object, "is_class") ? "1" : "0";
  if (const json::Array *kinds = object.getArray("member_kinds")) {
    signature += "|kinds=";
    for (const json::Value &kind : *kinds) {
      signature += scalarToString(kind);
      signature += ",";
    }
  }
  if (const json::Object *layout = object.getObject("layout")) {
    std::vector<std::string> fields;
    for (const auto &entry : *layout)
      fields.push_back(entry.first.str() + "=" + scalarToString(entry.second));
    std::sort(fields.begin(), fields.end());
    for (const std::string &field : fields) {
      signature += "|";
      signature += field;
    }
  }
  return signature;
}

std::optional<ModuleInfo> parseSummary(StringRef path) {
  ErrorOr<std::unique_ptr<MemoryBuffer>> buffer = MemoryBuffer::getFile(path);
  if (!buffer) {
    errs() << "cir-lto-index: cannot open '" << path
           << "': " << buffer.getError().message() << "\n";
    return std::nullopt;
  }

  Expected<json::Value> parsed = json::parse((*buffer)->getBuffer());
  if (!parsed) {
    errs() << "cir-lto-index: " << path << ": " << toString(parsed.takeError())
           << "\n";
    return std::nullopt;
  }

  const json::Object *root = parsed->getAsObject();
  if (!root) {
    errs() << "cir-lto-index: " << path << ": expected a JSON object\n";
    return std::nullopt;
  }

  std::string schema = getString(*root, "schema");
  unsigned schemaVersion = getUInt(*root, "schema_version");
  if (schema != "cir-summary" || schemaVersion != 1) {
    errs() << "cir-lto-index: " << path << ": unsupported summary schema '"
           << schema << "' version " << schemaVersion << "\n";
    return std::nullopt;
  }

  ModuleInfo module;
  module.path = path.str();
  module.id = labelForPath(path);
  module.module = getString(*root, "module");
  module.triple = getString(*root, "triple");
  module.targetABI = getString(*root, "target_abi");
  module.language = getString(*root, "language");
  if (std::optional<int64_t> width = root->getInteger("size_type_width"))
    module.sizeTypeWidth = *width;
  if (std::optional<int64_t> width = root->getInteger("int_type_width"))
    module.intTypeWidth = *width;

  struct SummaryType {
    std::string kind;
    std::string name;
    std::string pointee;
    std::string element;
    std::vector<std::string> members;
    std::vector<std::string> inputs;
    std::vector<std::string> returns;
    std::string recordLayout;
    bool hasLayout = false;
    bool incomplete = false;
  };
  std::map<std::string, SummaryType> summaryTypes;
  if (const json::Array *types = root->getArray("types")) {
    for (const json::Value &value : *types) {
      const json::Object *object = value.getAsObject();
      if (!object)
        continue;
      std::string id = getString(*object, "id");
      if (id.empty())
        continue;
      SummaryType info;
      info.kind = getString(*object, "kind");
      info.name = getString(*object, "name");
      info.pointee = getString(*object, "pointee");
      info.element = getString(*object, "element");
      info.members = getStringArray(*object, "members");
      info.inputs = getStringArray(*object, "inputs");
      info.returns = getStringArray(*object, "returns");
      info.hasLayout = object->getObject("layout") != nullptr;
      info.incomplete = getBool(*object, "incomplete");
      if (info.kind == "struct" || info.kind == "union" ||
          info.kind == "class")
        info.recordLayout = recordSignature(*object);
      summaryTypes.emplace(std::move(id), std::move(info));
    }
  }
  // Only records reachable from externally visible function signatures or
  // globals are ABI contracts between modules. File-local typedef structs
  // with the same name can legitimately have different layouts in different
  // TUs (e.g. jpeg's anonymous `savable_state` typedefs).
  auto isLocalLinkage = [](StringRef linkage) {
    return linkage == "internal" || linkage == "private" ||
           linkage == "cir_private" || linkage == "local";
  };
  std::vector<std::string> abiRoots;
  std::vector<std::string> abiRootRecords;

  if (const json::Array *functions = root->getArray("functions")) {
    for (const json::Value &value : *functions) {
      const json::Object *object = value.getAsObject();
      if (!object)
        continue;
      FunctionInfo function;
      function.name = getString(*object, "name");
      function.type = getString(*object, "type");
      function.linkage = getString(*object, "linkage", "external");
      if (!isLocalLinkage(function.linkage)) {
        if (const json::Object *signature = object->getObject("signature")) {
          const json::Array *inputs = signature->getArray("inputs");
          if (inputs)
            for (const json::Value &input : *inputs)
              if (std::optional<StringRef> id = input.getAsString())
                abiRoots.push_back(id->str());
          const json::Array *returns = signature->getArray("returns");
          if (returns)
            for (const json::Value &ret : *returns)
              if (std::optional<StringRef> id = ret.getAsString())
                abiRoots.push_back(id->str());
        }
      }
      function.visibility = getString(*object, "visibility", "default");
      function.symVisibility = getString(*object, "sym_visibility");
      function.aliasee = getString(*object, "aliasee");
      function.hasComdat = object->get("comdat") != nullptr;
      function.comdat = getString(*object, "comdat");
      function.isDeclaration = getBool(*object, "is_declaration");
      function.addressTaken = getBool(*object, "address_taken");
      function.usesLocalState = getBool(*object, "uses_local_state");
      function.usesTLS = getBool(*object, "uses_tls");
      function.usesGuardedStatic = getBool(*object, "uses_guarded_static");
      function.usesEH = getBool(*object, "uses_eh");
      function.usesVarArgs = getBool(*object, "uses_varargs");
      function.noInline = getString(*object, "inline_kind") == "no_inline";
      function.bodyFingerprint = getString(*object, "body_fingerprint");
      function.ops = getUInt(*object, "ops");
      function.loops = getUInt(*object, "loops");
      module.functions.push_back(std::move(function));
    }
  }

  if (const json::Array *globals = root->getArray("globals")) {
    for (const json::Value &value : *globals) {
      const json::Object *object = value.getAsObject();
      if (!object)
        continue;
      GlobalInfo global;
      global.name = getString(*object, "name");
      global.linkage = getString(*object, "linkage", "external");
      if (!isLocalLinkage(global.linkage)) {
        std::string typeId = getString(*object, "type");
        if (!typeId.empty())
          abiRoots.push_back(typeId);
      }
      global.visibility = getString(*object, "visibility", "default");
      global.symVisibility = getString(*object, "sym_visibility");
      global.aliasee = getString(*object, "aliasee");
      global.hasComdat = object->get("comdat") != nullptr;
      global.comdat = getString(*object, "comdat");
      global.constant = getBool(*object, "constant");
      global.isTLS = getBool(*object, "is_tls");
      global.hasDynamicInitGuard = getBool(*object, "has_dynamic_init_guard");
      global.hasInitializer = getBool(*object, "has_initializer");
      global.isDeclaration =
          getBool(*object, "is_declaration", !global.hasInitializer);
      global.addressTaken = getBool(*object, "address_taken");
      global.written = getBool(*object, "written");
      global.escaped = getBool(*object, "escaped");
      global.functionTargetsExact = getBool(*object, "function_targets_exact");
      global.functionTargets = getStringArray(*object, "function_targets");
      global.functionTargetOrder =
          getStringArray(*object, "function_target_order");
      global.vtableSlots = getNestedStringArray(*object, "vtable_slots");
      module.globals.push_back(std::move(global));
    }
  }

  std::set<std::string> visitedTypes;
  while (!abiRoots.empty()) {
    std::string id = std::move(abiRoots.back());
    abiRoots.pop_back();
    if (!visitedTypes.insert(id).second)
      continue;
    auto it = summaryTypes.find(id);
    if (it == summaryTypes.end())
      continue;
    const SummaryType &info = it->second;
    if (info.kind == "struct" || info.kind == "union" ||
        info.kind == "class") {
      // Anonymous records get per-module names such as "anon.0"; comparing
      // them by name across modules is meaningless. Incomplete named records
      // may legitimately have no layout in one module, so they cannot be
      // used as an ABI equality fact either.
      if (!info.name.empty() && info.name != "<anonymous>" &&
          !StringRef(info.name).starts_with("anon.") && !info.incomplete &&
          info.hasLayout)
        module.recordLayouts[info.name] = info.recordLayout;
      for (const std::string &member : info.members)
        abiRoots.push_back(member);
    } else if (info.kind == "pointer") {
      if (!info.pointee.empty())
        abiRoots.push_back(info.pointee);
    } else if (info.kind == "array") {
      if (!info.element.empty())
        abiRoots.push_back(info.element);
    } else if (info.kind == "function") {
      for (const std::string &input : info.inputs)
        abiRoots.push_back(input);
      for (const std::string &ret : info.returns)
        abiRoots.push_back(ret);
    }
  }

  if (const json::Object *callGraph = root->getObject("call_graph")) {
    if (const json::Array *direct = callGraph->getArray("direct")) {
      for (const json::Value &value : *direct) {
        const json::Object *object = value.getAsObject();
        if (!object)
          continue;
        module.directCalls.push_back({getString(*object, "caller"),
                                      getString(*object, "callee"),
                                      getString(*object, "kind", "unknown")});
      }
    }
    if (const json::Array *indirect = callGraph->getArray("indirect")) {
      for (const json::Value &value : *indirect) {
        const json::Object *object = value.getAsObject();
        if (!object)
          continue;
        IndirectCall call;
        call.caller = getString(*object, "caller");
        call.loc = getString(*object, "loc");
        call.callId = getUInt(*object, "call_id");
        call.resolved = getBool(*object, "resolved");
        call.targetsComplete = getBool(*object, "targets_complete");
        call.targetsExact = getBool(*object, "targets_exact");
        call.targets = getStringArray(*object, "targets");
        call.globalSources = getStringArray(*object, "global_sources");
        call.functionSources = getStringArray(*object, "function_sources");
        call.isVirtual = getBool(*object, "virtual");
        call.virtualRecord = getString(*object, "virtual_record");
        if (std::optional<int64_t> slot = object->getInteger("virtual_slot"))
          call.virtualSlot = static_cast<uint64_t>(*slot);
        call.virtualFunctionType = getString(*object, "virtual_fn_type");
        module.indirectCalls.push_back(std::move(call));
      }
    }
  }

  return module;
}

//===----------------------------------------------------------------------===//
// Cross-module symbol table
//===----------------------------------------------------------------------===//

struct Symbol {
  std::string name;
  std::string type;
  std::string linkage;
  std::string visibility = "default";
  std::string symVisibility;
  std::string aliasee;
  std::string comdat;
  bool hasComdat = false;
  bool isAlias = false;
  std::vector<size_t> definitions;
  std::vector<std::string> definitionLinkages;
  std::vector<std::string> definitionSignatures;
  std::vector<std::string> definitionFingerprints;
  std::vector<size_t> declarations;
  unsigned strongDefinitions = 0;
  unsigned weakDefinitions = 0;
  unsigned availableExternallyDefinitions = 0;
  std::vector<size_t> availableExternallyModules;
  std::optional<size_t> prevailingDefinition;
  std::optional<size_t> optimizationDefinition;
  bool addressTaken = false;
  std::set<size_t> addressTakenModules;
  bool crossModuleReferenced = false;
  bool usesLocalState = false;
  bool usesTLS = false;
  bool usesGuardedStatic = false;
  bool usesEH = false;
  bool usesVarArgs = false;
  bool noInline = false;
  unsigned ops = 0;
  unsigned loops = 0;
  bool constant = false;
  bool isTLS = false;
  bool hasDynamicInitGuard = false;
  bool written = false;
  bool escaped = false;
  bool functionTargetsExact = false;
  std::vector<std::string> functionTargets;
  std::vector<std::string> functionTargetOrder;
  std::vector<std::vector<std::string>> vtableSlots;

  bool isAmbiguous() const { return strongDefinitions > 1; }
};

/// Returns a non-empty reason when importing this function would duplicate
/// state or copy unsupported control flow into the caller module.
std::string importSafetyReason(const Symbol &symbol) {
  if (symbol.noInline)
    return "no_inline";
  if (symbol.usesGuardedStatic)
    return "guarded_static";
  if (symbol.usesTLS)
    return "tls";
  if (symbol.usesEH)
    return "eh";
  if (symbol.usesVarArgs)
    return "varargs";
  if (symbol.usesLocalState)
    return "local_state";
  return {};
}

bool isLocalLinkage(StringRef linkage) {
  // CIR spells private linkage "cir_private" to avoid clashing with
  // MLIR's symbol visibility keyword. Both formats are accepted so
  // summaries produced by older tools remain readable.
  return linkage == "internal" || linkage == "private" ||
         linkage == "cir_private";
}

bool isWeakLinkage(StringRef linkage) {
  return linkage == "weak" || linkage == "weak_odr" || linkage == "linkonce" ||
         linkage == "linkonce_odr" || linkage == "common";
}

bool isAvailableExternallyLinkage(StringRef linkage) {
  return linkage == "available_externally";
}

/// Split `!cir.func<(...) -> ret>` into parameter type strings and the raw
/// return spelling. The first parameter of a virtual method is the implicit
/// `this` pointer, which differs between base and derived classes and is
/// ignored by the virtual signature comparison.
bool splitFunctionType(StringRef text, std::vector<std::string> &params,
                       std::string &returns) {
  constexpr StringLiteral prefix = "!cir.func<";
  if (!text.consume_front(prefix) || text.empty() || text.front() != '(')
    return false;

  int parenDepth = 0;
  int angleDepth = 0;
  int bracketDepth = 0;
  size_t close = StringRef::npos;
  for (size_t i = 0; i < text.size(); ++i) {
    char c = text[i];
    if (c == '(')
      ++parenDepth;
    else if (c == ')') {
      --parenDepth;
      if (parenDepth == 0) {
        close = i;
        break;
      }
    } else if (c == '<')
      ++angleDepth;
    else if (c == '>')
      --angleDepth;
    else if (c == '[')
      ++bracketDepth;
    else if (c == ']')
      --bracketDepth;
  }
  if (close == StringRef::npos)
    return false;

  StringRef paramsText = text.slice(1, close);
  if (paramsText.trim().empty()) {
    StringRef rest = text.drop_front(close + 1).trim();
    if (!rest.consume_front("->"))
      return false;
    returns = rest.trim().str();
    return true;
  }
  size_t start = 0;
  parenDepth = angleDepth = bracketDepth = 0;
  for (size_t i = 0; i <= paramsText.size(); ++i) {
    char c = i < paramsText.size() ? paramsText[i] : ',';
    if (c == '(')
      ++parenDepth;
    else if (c == ')')
      --parenDepth;
    else if (c == '<')
      ++angleDepth;
    else if (c == '>')
      --angleDepth;
    else if (c == '[')
      ++bracketDepth;
    else if (c == ']')
      --bracketDepth;
    if (c == ',' && parenDepth == 0 && angleDepth == 0 && bracketDepth == 0) {
      params.push_back(paramsText.slice(start, i).trim().str());
      start = i + 1;
    }
  }

  StringRef rest = text.drop_front(close + 1).trim();
  if (!rest.consume_front("->"))
    return false;
  returns = rest.trim().str();
  return true;
}

bool virtualSignaturesMatch(StringRef callType, StringRef targetType) {
  std::vector<std::string> callParams;
  std::vector<std::string> targetParams;
  std::string callReturn;
  std::string targetReturn;
  if (!splitFunctionType(callType, callParams, callReturn) ||
      !splitFunctionType(targetType, targetParams, targetReturn))
    return false;
  if (callParams.size() != targetParams.size() || callReturn != targetReturn)
    return false;
  for (size_t i = 1; i < callParams.size(); ++i)
    if (callParams[i] != targetParams[i])
      return false;
  return true;
}

std::optional<size_t> uniqueDefinition(const Symbol &symbol) {
  if (symbol.isAlias)
    return std::nullopt;
  if (symbol.prevailingDefinition)
    return symbol.prevailingDefinition;
  if (symbol.optimizationDefinition)
    return symbol.optimizationDefinition;
  // Local symbols are not run through prevailing-definition resolution, but
  // they still have exactly one definition.
  if (symbol.definitions.size() == 1 &&
      symbol.availableExternallyDefinitions == 0)
    return symbol.definitions[0];
  return std::nullopt;
}

struct TargetRef {
  size_t module;
  std::string name;
};

struct ResolvedDirect {
  size_t callerModule;
  std::string caller;
  std::string callee;
  std::string kind;
  std::optional<size_t> calleeModule;
  // For a call through a function alias, `callee` is the alias spelling used
  // at the call site while `importCallee` is the aliasee whose body must be
  // imported. For ordinary calls both are equal.
  std::string importCallee;
  Symbol *calleeSymbol = nullptr;
  bool viaAlias = false;
};

struct ResolvedIndirect {
  size_t callerModule;
  std::string caller;
  std::string loc;
  unsigned callId = 0;
  bool resolved = false;
  bool newlyResolved = false;
  bool targetsExact = false;
  std::string resolution;
  std::vector<TargetRef> targets;
  std::vector<std::string> globalSources;
  std::vector<std::string> functionSources;
  bool isVirtual = false;
  std::string virtualRecord;
  uint64_t virtualSlot = 0;
  std::string virtualFunctionType;
};

struct InternalizeCandidate {
  std::string name;
  std::string kind;
};

struct ImportRejection {
  std::string callee;
  std::string module;
  std::string reason;
};

struct PromotionCandidate {
  size_t edge;
  std::vector<TargetRef> targets;
};

struct Plan {
  size_t module;
  std::vector<size_t> resolvedIndirect;
  std::vector<size_t> crossModuleDirect;
  std::vector<size_t> inlineCandidates;
  std::vector<size_t> importCandidates;
  std::vector<ImportRejection> importRejections;
  std::vector<PromotionCandidate> promotions;
  std::vector<InternalizeCandidate> internalize;
  unsigned importBudgetUsed = 0;
  unsigned importColdRejected = 0;
  std::vector<size_t> unresolvedIndirect;
  std::vector<size_t> unresolvedExternal;
};

/// Resolution of a function name through any chain of function aliases.
struct FunctionResolution {
  std::string bodyName;
  size_t bodyModule = 0;
  Symbol *symbol = nullptr;
  size_t aliasModule = 0;
  bool viaAlias = false;
};

/// Follow function aliases to the canonical body. The alias spelling is kept
/// separately by the caller so that call sites can be redirected without
/// breaking symbol visibility (the aliasee may be local to its module).
std::optional<FunctionResolution> resolveFunctionDefinition(
    StringRef name, size_t callerModule,
    std::vector<std::map<std::string, Symbol>> &localFunctions,
    std::map<std::string, Symbol> &externalFunctions) {
  std::string current = name.str();
  size_t context = callerModule;
  bool viaAlias = false;
  size_t aliasModule = callerModule;
  std::set<std::string> visited;
  for (unsigned depth = 0; depth < 16; ++depth) {
    std::string key = std::to_string(context) + ":" + current;
    if (!visited.insert(key).second)
      return std::nullopt;

    Symbol *symbol = nullptr;
    bool local = false;
    auto localIt = localFunctions[context].find(current);
    if (localIt != localFunctions[context].end()) {
      symbol = &localIt->second;
      local = true;
    } else {
      auto externalIt = externalFunctions.find(current);
      if (externalIt != externalFunctions.end())
        symbol = &externalIt->second;
    }
    if (!symbol)
      return std::nullopt;

    if (!symbol->isAlias) {
      std::optional<size_t> definition = uniqueDefinition(*symbol);
      if (!definition)
        return std::nullopt;
      FunctionResolution resolution;
      resolution.bodyName = current;
      resolution.bodyModule = local ? context : *definition;
      resolution.symbol = symbol;
      resolution.aliasModule = viaAlias ? aliasModule : resolution.bodyModule;
      resolution.viaAlias = viaAlias;
      return resolution;
    }

    size_t definitionModule = context;
    if (!local) {
      if (symbol->definitions.empty())
        return std::nullopt;
      definitionModule = *std::min_element(symbol->definitions.begin(),
                                           symbol->definitions.end());
    }
    if (!viaAlias)
      aliasModule = definitionModule;
    viaAlias = true;
    if (symbol->aliasee.empty())
      return std::nullopt;
    current = symbol->aliasee;
    context = definitionModule;
  }
  return std::nullopt;
}

const Symbol *
findGlobalDefinition(StringRef name, size_t callerModule,
                     std::vector<std::map<std::string, Symbol>> &localGlobals,
                     std::map<std::string, Symbol> &externalGlobals) {
  std::string current = name.str();
  size_t context = callerModule;
  std::set<std::string> visited;
  for (unsigned depth = 0; depth < 16; ++depth) {
    std::string key = std::to_string(context) + ":" + current;
    if (!visited.insert(key).second)
      return nullptr;

    Symbol *symbol = nullptr;
    bool local = false;
    auto localIt = localGlobals[context].find(current);
    if (localIt != localGlobals[context].end()) {
      symbol = &localIt->second;
      local = true;
    } else {
      auto externalIt = externalGlobals.find(current);
      if (externalIt != externalGlobals.end())
        symbol = &externalIt->second;
    }
    if (!symbol)
      return nullptr;

    if (!symbol->isAlias) {
      if (symbol->definitions.empty() || symbol->isAmbiguous())
        return nullptr;
      return symbol;
    }

    size_t definitionModule = context;
    if (!local) {
      if (symbol->definitions.empty())
        return nullptr;
      definitionModule = *std::min_element(symbol->definitions.begin(),
                                           symbol->definitions.end());
    }
    if (symbol->aliasee.empty())
      return nullptr;
    current = symbol->aliasee;
    context = definitionModule;
  }
  return nullptr;
}

/// Tarjan SCCs over the direct call graph restricted to external functions.
/// Tarjan pops a component only after all components it can reach, so a lower
/// component id means "closer to the leaves": callees before callers.
std::map<std::string, int>
computeImportRanks(const std::vector<ResolvedDirect> &directEdges,
                   const std::map<std::string, Symbol> &externalFunctions) {
  std::map<std::string, std::set<std::string>> graph;
  for (const ResolvedDirect &edge : directEdges) {
    if (!edge.calleeModule)
      continue;
    const std::string &callee =
        edge.importCallee.empty() ? edge.callee : edge.importCallee;
    if (!externalFunctions.count(edge.caller) ||
        !externalFunctions.count(callee))
      continue;
    graph[edge.caller].insert(callee);
  }
  for (auto &entry : graph)
    for (const std::string &callee : entry.second)
      graph[callee];

  std::map<std::string, int> index;
  std::map<std::string, int> low;
  std::map<std::string, int> component;
  std::set<std::string> onStack;
  std::vector<std::string> stack;
  int nextIndex = 0;
  int componentCount = 0;

  std::function<void(const std::string &)> visit =
      [&](const std::string &node) {
        index[node] = low[node] = nextIndex++;
        stack.push_back(node);
        onStack.insert(node);

        for (const std::string &callee : graph[node]) {
          if (!index.count(callee)) {
            visit(callee);
            low[node] = std::min(low[node], low[callee]);
          } else if (onStack.count(callee)) {
            low[node] = std::min(low[node], index[callee]);
          }
        }

        if (low[node] != index[node])
          return;
        while (true) {
          std::string member = stack.back();
          stack.pop_back();
          onStack.erase(member);
          component[member] = componentCount;
          if (member == node)
            break;
        }
        ++componentCount;
      };

  for (const auto &entry : graph)
    if (!index.count(entry.first))
      visit(entry.first);
  return component;
}

/// Reject summaries that cannot be combined safely: different target ABI
/// facts or conflicting record layouts for the same named record.
bool verifyModuleCompatibility(const std::vector<ModuleInfo> &modules,
                               std::string &error) {
  if (modules.empty())
    return true;
  const ModuleInfo &base = modules.front();

  for (size_t i = 1; i < modules.size(); ++i) {
    const ModuleInfo &module = modules[i];
    if (module.triple != base.triple) {
      error = "ABI mismatch: triple '" + module.triple + "' in " + module.path +
              " vs '" + base.triple + "' in " + base.path;
      return false;
    }
    if (module.targetABI != base.targetABI) {
      error = "ABI mismatch: target ABI '" + module.targetABI + "' in " +
              module.path + " vs '" + base.targetABI + "' in " + base.path;
      return false;
    }
    if (module.language != base.language) {
      error = "ABI mismatch: language '" + module.language + "' in " +
              module.path + " vs '" + base.language + "' in " + base.path;
      return false;
    }
    if (module.sizeTypeWidth != base.sizeTypeWidth) {
      error = "ABI mismatch: size_t width " +
              std::to_string(module.sizeTypeWidth) + " in " + module.path +
              " vs " + std::to_string(base.sizeTypeWidth) + " in " + base.path;
      return false;
    }
    if (module.intTypeWidth != base.intTypeWidth) {
      error = "ABI mismatch: int width " + std::to_string(module.intTypeWidth) +
              " in " + module.path + " vs " +
              std::to_string(base.intTypeWidth) + " in " + base.path;
      return false;
    }
  }

  std::map<std::string, std::pair<std::string, std::string>> layouts;
  for (const ModuleInfo &module : modules) {
    for (const auto &entry : module.recordLayouts) {
      auto it = layouts.find(entry.first);
      if (it == layouts.end()) {
        layouts.emplace(entry.first, std::make_pair(module.path, entry.second));
        continue;
      }
      if (it->second.second != entry.second) {
        error = "ABI mismatch: record layout for '" + entry.first +
                "' differs between " + it->second.first + " and " + module.path;
        return false;
      }
    }
  }
  return true;
}

} // namespace

int main(int argc, char **argv) {
  cl::ParseCommandLineOptions(argc, argv, "CIR cross-module summary index\n");

  bool profitImport = ImportMode == "profit";
  if (!profitImport && ImportMode != "all") {
    errs() << "cir-lto-index: unknown --import-mode '" << ImportMode
           << "' (expected 'all' or 'profit')\n";
    return 1;
  }

  std::vector<ModuleInfo> modules;
  for (const std::string &input : Inputs) {
    std::optional<ModuleInfo> module = parseSummary(input);
    if (!module)
      return 1;
    modules.push_back(std::move(*module));
  }

  std::string abiError;
  if (!verifyModuleCompatibility(modules, abiError)) {
    errs() << "cir-lto-index: " << abiError << "\n";
    return 1;
  }

  std::map<std::string, uint64_t> callCounts;
  bool profileGuided = !ProfilePath.empty();
  if (profileGuided) {
    llvm::ErrorOr<std::unique_ptr<llvm::MemoryBuffer>> buffer =
        llvm::MemoryBuffer::getFile(ProfilePath);
    if (!buffer) {
      errs() << "cir-lto-index: cannot open profile '" << ProfilePath
             << "': " << buffer.getError().message() << "\n";
      return 1;
    }
    llvm::Expected<json::Value> parsed = json::parse((*buffer)->getBuffer());
    if (!parsed) {
      errs() << "cir-lto-index: cannot parse profile: "
             << llvm::toString(parsed.takeError()) << "\n";
      return 1;
    }
    const json::Object *root = parsed->getAsObject();
    const json::Object *functions =
        root ? root->getObject("functions") : nullptr;
    if (!functions) {
      errs() << "cir-lto-index: profile must contain a 'functions' object\n";
      return 1;
    }
    for (const auto &entry : *functions)
      if (std::optional<int64_t> count = entry.second.getAsInteger())
        callCounts[entry.first.str()] = static_cast<uint64_t>(*count);
  }
  auto callCountOf = [&](StringRef name) -> uint64_t {
    auto it = callCounts.find(name.str());
    return it == callCounts.end() ? 0 : it->second;
  };

  auto moduleId = [&](size_t index) -> const std::string & {
    return modules[index].id;
  };

  // Build the symbol table. External symbols are merged by name; internal
  // symbols stay module-local so that identical private names do not collide.
  std::map<std::string, Symbol> externalFunctions;
  std::map<std::string, Symbol> externalGlobals;
  std::vector<std::map<std::string, Symbol>> localFunctions(modules.size());
  std::vector<std::map<std::string, Symbol>> localGlobals(modules.size());

  for (size_t i = 0; i < modules.size(); ++i) {
    for (const FunctionInfo &info : modules[i].functions) {
      auto &map =
          isLocalLinkage(info.linkage) ? localFunctions[i] : externalFunctions;
      Symbol &symbol = map[info.name];
      symbol.name = info.name;
      symbol.linkage = info.linkage;
      if (!info.type.empty())
        symbol.type = info.type;
      if (!info.isDeclaration)
        symbol.visibility = info.visibility;
      else if (symbol.visibility == "default")
        symbol.visibility = info.visibility;
      if (!info.symVisibility.empty())
        symbol.symVisibility = info.symVisibility;
      if (!info.aliasee.empty()) {
        symbol.isAlias = true;
        symbol.aliasee = info.aliasee;
      }
      if (info.hasComdat) {
        symbol.hasComdat = true;
        symbol.comdat = info.comdat;
      }
      if (info.addressTaken)
        symbol.addressTakenModules.insert(i);
      symbol.usesLocalState |= info.usesLocalState;
      symbol.usesTLS |= info.usesTLS;
      symbol.usesGuardedStatic |= info.usesGuardedStatic;
      symbol.usesEH |= info.usesEH;
      symbol.usesVarArgs |= info.usesVarArgs;
      symbol.noInline |= info.noInline;
      if (info.isDeclaration) {
        symbol.declarations.push_back(i);
      } else {
        symbol.definitions.push_back(i);
        symbol.definitionLinkages.push_back(info.linkage);
        symbol.definitionSignatures.push_back(
            info.type + "|ops=" + std::to_string(info.ops) +
            "|loops=" + std::to_string(info.loops));
        symbol.definitionFingerprints.push_back(info.bodyFingerprint);
        if (!info.aliasee.empty()) {
          // An alias is a linker symbol, not a body to import or inline.
        } else if (isAvailableExternallyLinkage(info.linkage)) {
          ++symbol.availableExternallyDefinitions;
          symbol.availableExternallyModules.push_back(i);
        } else if (isWeakLinkage(info.linkage)) {
          ++symbol.weakDefinitions;
        } else {
          ++symbol.strongDefinitions;
        }
        symbol.ops = info.ops;
        symbol.loops = info.loops;
      }
      symbol.addressTaken |= info.addressTaken;
    }

    for (const GlobalInfo &info : modules[i].globals) {
      auto &map =
          isLocalLinkage(info.linkage) ? localGlobals[i] : externalGlobals;
      Symbol &symbol = map[info.name];
      symbol.name = info.name;
      symbol.linkage = info.linkage;
      if (!info.isDeclaration)
        symbol.visibility = info.visibility;
      else if (symbol.visibility == "default")
        symbol.visibility = info.visibility;
      if (!info.symVisibility.empty())
        symbol.symVisibility = info.symVisibility;
      if (!info.aliasee.empty()) {
        symbol.isAlias = true;
        symbol.aliasee = info.aliasee;
      }
      if (info.hasComdat) {
        symbol.hasComdat = true;
        symbol.comdat = info.comdat;
      }
      symbol.constant |= info.constant;
      symbol.isTLS |= info.isTLS;
      symbol.hasDynamicInitGuard |= info.hasDynamicInitGuard;
      symbol.written |= info.written;
      symbol.escaped |= info.escaped;
      if (info.addressTaken)
        symbol.addressTakenModules.insert(i);
      if (info.isDeclaration) {
        symbol.declarations.push_back(i);
      } else {
        symbol.definitions.push_back(i);
        symbol.definitionLinkages.push_back(info.linkage);
        if (!info.aliasee.empty()) {
          // Alias definitions resolve through their target, not themselves.
        } else if (isAvailableExternallyLinkage(info.linkage)) {
          ++symbol.availableExternallyDefinitions;
          symbol.availableExternallyModules.push_back(i);
        } else if (isWeakLinkage(info.linkage)) {
          ++symbol.weakDefinitions;
        } else {
          ++symbol.strongDefinitions;
        }
        symbol.functionTargets = info.functionTargets;
        symbol.functionTargetsExact = info.functionTargetsExact;
        if (!info.functionTargetOrder.empty())
          symbol.functionTargetOrder = info.functionTargetOrder;
        if (!info.vtableSlots.empty())
          symbol.vtableSlots = info.vtableSlots;
      }
      symbol.addressTaken |= info.addressTaken;
    }
  }

  // Resolve weak/strong definitions and pick a prevailing definition.
  auto resolvePrevailing = [&](std::map<std::string, Symbol> &symbols,
                               std::vector<std::string> &errors) {
    for (auto &entry : symbols) {
      Symbol &symbol = entry.second;
      if (symbol.definitions.empty())
        continue;
      if (symbol.isAlias) {
        // Alias bodies are empty; optimization must resolve the aliasee.
        symbol.prevailingDefinition = std::nullopt;
        symbol.optimizationDefinition = std::nullopt;
        continue;
      }
      std::optional<size_t> prevailing;
      if (symbol.strongDefinitions == 1) {
        for (size_t k = 0; k < symbol.definitions.size(); ++k)
          if (!isWeakLinkage(symbol.definitionLinkages[k]) &&
              !isAvailableExternallyLinkage(symbol.definitionLinkages[k]))
            prevailing = symbol.definitions[k];
      } else if (symbol.strongDefinitions > 1) {
        errors.push_back("multiple strong definitions of '" + symbol.name +
                         "'");
      } else if (symbol.weakDefinitions > 0) {
        size_t best = 0;
        bool found = false;
        for (size_t k = 0; k < symbol.definitions.size(); ++k) {
          if (!isWeakLinkage(symbol.definitionLinkages[k]))
            continue;
          size_t definition = symbol.definitions[k];
          if (!found || modules[definition].path < modules[best].path) {
            best = definition;
            found = true;
          }
        }
        if (found)
          prevailing = best;
      }
      symbol.prevailingDefinition = prevailing;
      if (prevailing) {
        symbol.optimizationDefinition = prevailing;
        for (size_t k = 0; k < symbol.definitions.size(); ++k)
          if (symbol.definitions[k] == *prevailing)
            symbol.linkage = symbol.definitionLinkages[k];
      } else if (!symbol.availableExternallyModules.empty()) {
        // available_externally bodies are not emitted, but one representative
        // can be imported/inlined or used as a devirtualization target.
        size_t best = symbol.availableExternallyModules.front();
        for (size_t module : symbol.availableExternallyModules)
          if (modules[module].path < modules[best].path)
            best = module;
        symbol.optimizationDefinition = best;
        for (size_t k = 0; k < symbol.definitions.size(); ++k)
          if (symbol.definitions[k] == best)
            symbol.linkage = symbol.definitionLinkages[k];
      }
    }
  };
  std::vector<std::string> linkageErrors;
  resolvePrevailing(externalFunctions, linkageErrors);
  resolvePrevailing(externalGlobals, linkageErrors);
  if (!linkageErrors.empty() && !AllowMultipleDefinitions.getValue()) {
    for (const std::string &message : linkageErrors)
      errs() << "cir-lto-index: " << message << "\n";
    return 1;
  }

  // A hidden symbol referenced from another module cannot be internalized
  // until that reference is imported or renamed too.
  for (size_t i = 0; i < modules.size(); ++i) {
    for (const GlobalInfo &global : modules[i].globals) {
      for (const std::string &target : global.functionTargets) {
        std::optional<FunctionResolution> resolution =
            resolveFunctionDefinition(target, i, localFunctions,
                                      externalFunctions);
        if (!resolution || resolution->bodyModule == i)
          continue;
        if (resolution->symbol)
          resolution->symbol->crossModuleReferenced = true;
        auto external = externalFunctions.find(target);
        if (external != externalFunctions.end())
          external->second.crossModuleReferenced = true;
      }
    }
  }

  // Resolve direct calls to definitions, including across modules.
  std::vector<ResolvedDirect> directEdges;
  for (size_t i = 0; i < modules.size(); ++i) {
    for (const DirectCall &call : modules[i].directCalls) {
      ResolvedDirect edge;
      edge.callerModule = i;
      edge.caller = call.caller;
      edge.callee = call.callee;

      std::optional<size_t> calleeModule;
      std::optional<FunctionResolution> resolution = resolveFunctionDefinition(
          call.callee, i, localFunctions, externalFunctions);
      if (resolution) {
        calleeModule = resolution->bodyModule;
        edge.importCallee = resolution->bodyName;
        edge.calleeSymbol = resolution->symbol;
        edge.viaAlias = resolution->viaAlias;
      }

      edge.calleeModule = calleeModule;
      if (!calleeModule)
        edge.kind = "external_unresolved";
      else if (*calleeModule == i)
        edge.kind = "intra_module";
      else
        edge.kind = "cross_module_defined";
      directEdges.push_back(std::move(edge));
    }
  }

  for (const ResolvedDirect &edge : directEdges)
    if (edge.calleeModule && *edge.calleeModule != edge.callerModule) {
      if (edge.calleeSymbol)
        edge.calleeSymbol->crossModuleReferenced = true;
      auto external = externalFunctions.find(edge.callee);
      if (external != externalFunctions.end())
        external->second.crossModuleReferenced = true;
    }

  // Resolve indirect calls. First use the targets already found by the
  // per-TU summary; if those do not name a definition, fall back to the
  // recorded global/local sources, which may be defined in another module.
  std::vector<ResolvedIndirect> indirectEdges;
  for (size_t i = 0; i < modules.size(); ++i) {
    for (const IndirectCall &call : modules[i].indirectCalls) {
      ResolvedIndirect edge;
      edge.callerModule = i;
      edge.caller = call.caller;
      edge.loc = call.loc;
      edge.callId = call.callId;
      edge.globalSources = call.globalSources;
      edge.functionSources = call.functionSources;
      edge.isVirtual = call.isVirtual;
      edge.virtualRecord = call.virtualRecord;
      edge.virtualSlot = call.virtualSlot;
      edge.virtualFunctionType = call.virtualFunctionType;

      auto addTarget = [&](StringRef name) {
        std::optional<FunctionResolution> resolution =
            resolveFunctionDefinition(name, i, localFunctions,
                                      externalFunctions);
        if (!resolution)
          return false;
        size_t targetModule = resolution->viaAlias ? resolution->aliasModule
                                                   : resolution->bodyModule;
        for (const TargetRef &target : edge.targets)
          if (target.module == targetModule && target.name == name)
            return true;
        edge.targets.push_back({targetModule, name.str()});
        return true;
      };

      bool missingTarget = false;
      for (const std::string &target : call.targets)
        if (!addTarget(target))
          missingTarget = true;

      // Whole-program facts about the globals this call reads through. The
      // per-TU summary may only say that a target set is structurally
      // complete; the index can promote it to exact if every module agrees
      // that the table is never written and its address never escapes.
      bool sourcesClean = !call.globalSources.empty();
      std::set<std::string> sourceTargetNames;
      for (const std::string &source : call.globalSources) {
        const Symbol *global =
            findGlobalDefinition(source, i, localGlobals, externalGlobals);
        if (!global || !global->functionTargetsExact || global->isAmbiguous() ||
            global->functionTargets.empty() ||
            !(global->constant || (!global->written && !global->escaped))) {
          sourcesClean = false;
          continue;
        }
        sourceTargetNames.insert(global->functionTargets.begin(),
                                 global->functionTargets.end());
      }
      if (!call.targets.empty()) {
        if (!call.targetsComplete) {
          sourcesClean = false;
        } else {
          std::set<std::string> summaryTargets(call.targets.begin(),
                                               call.targets.end());
          if (sourceTargetNames != summaryTargets)
            sourcesClean = false;
        }
      } else if (call.globalSources.empty()) {
        sourcesClean = false;
      }

      bool fromGlobal = false;
      bool fromFunction = false;
      if (edge.targets.empty()) {
        for (const std::string &source : call.globalSources) {
          const Symbol *global =
              findGlobalDefinition(source, i, localGlobals, externalGlobals);
          if (!global)
            continue;
          for (const std::string &target : global->functionTargets) {
            bool added = addTarget(target);
            fromGlobal |= added;
            if (!added)
              missingTarget = true;
          }
        }
        for (const std::string &source : call.functionSources) {
          bool added = addTarget(source);
          fromFunction |= added;
          if (!added)
            missingTarget = true;
        }
      }

      if (edge.targets.empty()) {
        edge.resolution = "unresolved";
      } else if (fromGlobal) {
        edge.resolution = "cross_module_global";
      } else if (fromFunction) {
        edge.resolution = "cross_module_symbol";
      } else if (call.resolved) {
        bool crossModule = false;
        for (const TargetRef &target : edge.targets)
          crossModule |= target.module != i;
        edge.resolution = crossModule ? "cross_module_target" : "within_module";
      } else {
        edge.resolution = "resolved";
      }

      edge.resolved = !edge.targets.empty();
      edge.newlyResolved = !call.resolved && edge.resolved;

      bool complete = call.targetsComplete;
      if (call.targets.empty() && sourcesClean)
        complete = true;
      bool exact =
          call.targetsExact ||
          (sourcesClean && (call.targets.empty() || call.targetsComplete));
      if (missingTarget) {
        complete = false;
        exact = false;
      }
      edge.targetsExact = exact && complete && edge.resolved;

      std::sort(edge.targets.begin(), edge.targets.end(),
                [&](const TargetRef &a, const TargetRef &b) {
                  if (a.module != b.module)
                    return moduleId(a.module) < moduleId(b.module);
                  return a.name < b.name;
                });
      edge.targets.erase(
          std::unique(edge.targets.begin(), edge.targets.end(),
                      [](const TargetRef &a, const TargetRef &b) {
                        return a.module == b.module && a.name == b.name;
                      }),
          edge.targets.end());

      indirectEdges.push_back(std::move(edge));
    }
  }

  // Closed-world virtual-call promotion: if every vtable slot that could
  // satisfy this call resolves to a small set of defined methods, the caller
  // can guard on the loaded function pointer and fall back to the indirect
  // call. This is deliberately conservative and only emitted on request.
  std::vector<std::vector<TargetRef>> promotionTargets(indirectEdges.size());
  if (PromoteVirtual && MaxPromotionTargets > 0) {
    auto collectCandidates = [&](const ResolvedIndirect &edge) {
      std::vector<TargetRef> candidates;
      std::set<std::pair<size_t, std::string>> seen;
      auto considerTable = [&](const Symbol &table, size_t homeModule) {
        for (const std::vector<std::string> &group : table.vtableSlots) {
          if (edge.virtualSlot >= group.size())
            continue;
          const std::string &name = group[edge.virtualSlot];
          if (name.empty())
            continue;
          std::optional<FunctionResolution> resolution =
              resolveFunctionDefinition(name, homeModule, localFunctions,
                                        externalFunctions);
          if (!resolution || !resolution->symbol || resolution->viaAlias)
            continue;
          if (!virtualSignaturesMatch(edge.virtualFunctionType,
                                      resolution->symbol->type))
            continue;
          auto key = std::make_pair(resolution->bodyModule, name);
          if (!seen.insert(key).second)
            continue;
          candidates.push_back({resolution->bodyModule, name});
        }
      };

      for (const auto &entry : externalGlobals) {
        const Symbol &table = entry.second;
        if (table.vtableSlots.empty())
          continue;
        std::optional<size_t> home = table.optimizationDefinition;
        if (!home && table.definitions.size() == 1)
          home = table.definitions.front();
        if (home)
          considerTable(table, *home);
      }
      for (size_t i = 0; i < localGlobals.size(); ++i)
        for (const auto &entry : localGlobals[i])
          if (!entry.second.vtableSlots.empty())
            considerTable(entry.second, i);
      return candidates;
    };

    for (size_t i = 0; i < indirectEdges.size(); ++i) {
      const ResolvedIndirect &edge = indirectEdges[i];
      if (edge.resolved || !edge.isVirtual || edge.virtualFunctionType.empty())
        continue;
      std::vector<TargetRef> candidates = collectCandidates(edge);
      if (candidates.empty())
        continue;
      if (profileGuided) {
        std::stable_sort(candidates.begin(), candidates.end(),
                         [&](const TargetRef &a, const TargetRef &b) {
                           uint64_t callsA = callCountOf(a.name);
                           uint64_t callsB = callCountOf(b.name);
                           if (callsA != callsB)
                             return callsA > callsB;
                           return a.name < b.name;
                         });
        candidates.erase(std::remove_if(candidates.begin(), candidates.end(),
                                        [&](const TargetRef &target) {
                                          return callCountOf(target.name) == 0;
                                        }),
                         candidates.end());
      }
      if (candidates.size() > MaxPromotionTargets.getValue()) {
        if (!profileGuided)
          continue;
        candidates.resize(MaxPromotionTargets.getValue());
      }
      if (candidates.empty())
        continue;
      promotionTargets[i] = std::move(candidates);
    }
  }

  for (const ResolvedIndirect &edge : indirectEdges)
    for (const TargetRef &target : edge.targets) {
      std::optional<FunctionResolution> resolution = resolveFunctionDefinition(
          target.name, edge.callerModule, localFunctions, externalFunctions);
      if (!resolution || resolution->bodyModule == edge.callerModule)
        continue;
      if (resolution->symbol)
        resolution->symbol->crossModuleReferenced = true;
      auto external = externalFunctions.find(target.name);
      if (external != externalFunctions.end())
        external->second.crossModuleReferenced = true;
    }

  // Local dependency graph used for a closure-aware import budget. The
  // import pass clones every local-linkage function reachable from a root,
  // so charging only the root's own ops badly underestimates large closures.
  std::map<std::pair<size_t, std::string>, std::set<std::string>>
      importLocalDeps;
  for (const ResolvedDirect &edge : directEdges) {
    if (!edge.calleeModule || *edge.calleeModule != edge.callerModule)
      continue;
    if (localFunctions[edge.callerModule].count(edge.callee))
      importLocalDeps[{edge.callerModule, edge.caller}].insert(edge.callee);
  }
  for (const ResolvedIndirect &edge : indirectEdges)
    for (const TargetRef &target : edge.targets)
      if (target.module == edge.callerModule &&
          localFunctions[edge.callerModule].count(target.name))
        importLocalDeps[{edge.callerModule, edge.caller}].insert(target.name);

  auto importClosureOps = [&](size_t module, const std::string &rootName,
                              const Symbol *rootSymbol) -> unsigned {
    std::set<std::string> visited;
    unsigned total = 0;
    std::function<void(const std::string &)> visit =
        [&](const std::string &name) {
          if (!visited.insert(name).second)
            return;
          auto local = localFunctions[module].find(name);
          if (local == localFunctions[module].end())
            return;
          total += local->second.ops;
          auto deps = importLocalDeps.find({module, name});
          if (deps == importLocalDeps.end())
            return;
          for (const std::string &dependency : deps->second)
            visit(dependency);
        };
    if (localFunctions[module].count(rootName)) {
      visit(rootName);
    } else {
      total += rootSymbol ? rootSymbol->ops : 0;
      auto deps = importLocalDeps.find({module, rootName});
      if (deps != importLocalDeps.end())
        for (const std::string &dependency : deps->second)
          visit(dependency);
    }
    return total;
  };

  // Per-module plans.
  std::vector<Plan> plans(modules.size());
  for (size_t i = 0; i < plans.size(); ++i)
    plans[i].module = i;
  for (size_t i = 0; i < promotionTargets.size(); ++i)
    if (!promotionTargets[i].empty())
      plans[indirectEdges[i].callerModule].promotions.push_back(
          {i, std::move(promotionTargets[i])});
  for (size_t i = 0; i < directEdges.size(); ++i) {
    const ResolvedDirect &edge = directEdges[i];
    if (edge.kind == "cross_module_defined") {
      plans[edge.callerModule].crossModuleDirect.push_back(i);
      if (edge.calleeSymbol) {
        std::string unsafeReason = importSafetyReason(*edge.calleeSymbol);
        if (!unsafeReason.empty()) {
          plans[edge.callerModule].importRejections.push_back(
              {edge.callee, moduleId(*edge.calleeModule), unsafeReason});
        } else {
          uint64_t calls = callCountOf(edge.callee);
          if (calls == 0 && edge.importCallee != edge.callee)
            calls = callCountOf(edge.importCallee);
          bool sizeEligible = edge.calleeSymbol->ops <= InlineThreshold;
          bool hotEligible = profileGuided &&
                             HotInlineThreshold.getValue() > 0 && calls > 0 &&
                             edge.calleeSymbol->ops <= HotInlineThreshold;
          if (sizeEligible || hotEligible)
            plans[edge.callerModule].inlineCandidates.push_back(i);
        }
      }
    } else if (edge.kind == "external_unresolved") {
      plans[edge.callerModule].unresolvedExternal.push_back(i);
    }
  }

  // Import lists: order candidates bottom-up (callee SCCs first) and stop at
  // the per-module operation budget. The import pass computes the exact
  // dependency closure from the source CIR.
  std::map<std::string, int> importRank =
      computeImportRanks(directEdges, externalFunctions);
  auto rankOf = [&](const std::string &name) {
    auto it = importRank.find(name);
    return it == importRank.end() ? 1000000 : it->second;
  };
  for (Plan &plan : plans) {
    std::vector<size_t> candidates = plan.inlineCandidates;
    std::sort(
        candidates.begin(), candidates.end(), [&](size_t lhs, size_t rhs) {
          const ResolvedDirect &a = directEdges[lhs];
          const ResolvedDirect &b = directEdges[rhs];
          auto edgeCallCount = [&](const ResolvedDirect &edge) {
            uint64_t calls = callCountOf(edge.callee);
            if (calls == 0 && edge.importCallee != edge.callee)
              calls = callCountOf(edge.importCallee);
            return calls;
          };
          auto rankName = [](const ResolvedDirect &edge) {
            return edge.importCallee.empty() ? edge.callee : edge.importCallee;
          };
          if (profileGuided) {
            uint64_t callsA = edgeCallCount(a);
            uint64_t callsB = edgeCallCount(b);
            if (callsA != callsB)
              return callsA > callsB;
          }
          int rankA = rankOf(rankName(a));
          int rankB = rankOf(rankName(b));
          if (rankA != rankB)
            return rankA < rankB;
          if (a.callee != b.callee)
            return a.callee < b.callee;
          return a.caller < b.caller;
        });
    unsigned used = 0;
    std::set<std::string> selectedRoots;
    for (size_t index : candidates) {
      const ResolvedDirect &edge = directEdges[index];
      const Symbol *symbol = edge.calleeSymbol;
      if (!symbol)
        continue;
      std::string rootName =
          edge.importCallee.empty() ? edge.callee : edge.importCallee;
      if (!selectedRoots.insert(rootName).second)
        continue;
      uint64_t calls = callCountOf(edge.callee);
      if (calls == 0 && edge.importCallee != edge.callee)
        calls = callCountOf(edge.importCallee);
      if (profileGuided && calls == 0) {
        ++plan.importColdRejected;
        continue;
      }
      unsigned closureOps =
          importClosureOps(*edge.calleeModule, rootName, symbol);
      if (symbol->ops > InlineThreshold &&
          closureOps > HotClosureBudget.getValue()) {
        plan.importRejections.push_back(
            {edge.callee, moduleId(*edge.calleeModule), "hot_closure_budget"});
        continue;
      }
      if (profitImport) {
        // Profitability is a cost gate first: importing a large closure rarely
        // pays for the extra code on hot memory-bound workloads. With a
        // profile, also require a minimum observed call count so static call
        // sites in cold code are not imported merely because they are small.
        if (profileGuided && calls < ImportMinCalls.getValue()) {
          plan.importRejections.push_back(
              {edge.callee, moduleId(*edge.calleeModule), "profit_cold"});
          continue;
        }
        if (closureOps > ImportMaxClosureOps.getValue()) {
          plan.importRejections.push_back(
              {edge.callee, moduleId(*edge.calleeModule), "profit_closure"});
          continue;
        }
      }
      if (used + closureOps > ImportBudget.getValue()) {
        plan.importRejections.push_back(
            {edge.callee, moduleId(*edge.calleeModule), "closure_budget"});
        continue;
      }
      plan.importCandidates.push_back(index);
      used += closureOps;
    }
    plan.importBudgetUsed = used;
  }
  for (size_t i = 0; i < indirectEdges.size(); ++i) {
    const ResolvedIndirect &edge = indirectEdges[i];
    if (edge.resolved)
      plans[edge.callerModule].resolvedIndirect.push_back(i);
    else
      plans[edge.callerModule].unresolvedIndirect.push_back(i);
  }

  // Internalize hidden symbols that have a unique definition, are never
  // referenced from another module and are not address-taken elsewhere.
  auto addInternalizeCandidate = [&](const std::string &name,
                                     const Symbol &symbol, bool isFunction) {
    // The executable entry point must stay externally visible even when the
    // whole program was compiled with hidden visibility.
    if (isFunction && (name == "main" || name == "_main" || name == "wmain"))
      return;
    if (!symbol.prevailingDefinition || symbol.isAmbiguous())
      return;
    if (symbol.hasComdat)
      return;
    if (symbol.visibility != "hidden")
      return;
    if (symbol.crossModuleReferenced)
      return;
    size_t definitionModule = *symbol.prevailingDefinition;
    for (size_t module : symbol.addressTakenModules)
      if (module != definitionModule)
        return;
    plans[definitionModule].internalize.push_back(
        {name, isFunction ? "function" : "global"});
  };
  for (const auto &entry : externalFunctions)
    addInternalizeCandidate(entry.first, entry.second, /*isFunction=*/true);
  for (const auto &entry : externalGlobals)
    addInternalizeCandidate(entry.first, entry.second, /*isFunction=*/false);
  for (Plan &plan : plans) {
    std::sort(plan.internalize.begin(), plan.internalize.end(),
              [](const InternalizeCandidate &a, const InternalizeCandidate &b) {
                if (a.name != b.name)
                  return a.name < b.name;
                return a.kind < b.kind;
              });
    std::sort(plan.importRejections.begin(), plan.importRejections.end(),
              [](const ImportRejection &a, const ImportRejection &b) {
                return std::tie(a.callee, a.module, a.reason) <
                       std::tie(b.callee, b.module, b.reason);
              });
    plan.importRejections.erase(
        std::unique(plan.importRejections.begin(), plan.importRejections.end(),
                    [](const ImportRejection &a, const ImportRejection &b) {
                      return a.callee == b.callee && a.module == b.module &&
                             a.reason == b.reason;
                    }),
        plan.importRejections.end());
  }

  // Emit the index.
  std::string jsonText;
  raw_string_ostream os(jsonText);
  json::OStream j(os, 2);
  j.object([&] {
    j.attribute("schema", "cir-lto-index");
    j.attribute("schema_version", 1);
    j.attribute("producer", "cir-lto-index");
    j.attribute("producer_version", clang::getClangFullVersion());
    j.attribute("abi_compatible", true);
    j.attribute("profile_guided", profileGuided);
    j.attribute("inline_threshold", InlineThreshold.getValue());
    j.attribute("import_budget", ImportBudget.getValue());
    j.attribute("import_mode", ImportMode.getValue());
    j.attribute("import_max_closure_ops", ImportMaxClosureOps.getValue());
    j.attribute("import_min_calls", ImportMinCalls.getValue());
    j.attribute("promote_virtual", PromoteVirtual.getValue());
    j.attribute("max_promotion_targets", MaxPromotionTargets.getValue());

    j.attributeArray("modules", [&] {
      for (const ModuleInfo &module : modules) {
        j.object([&] {
          j.attribute("path", module.path);
          j.attribute("id", module.id);
          j.attribute("module", module.module);
          j.attribute("triple", module.triple);
          j.attribute("target_abi", module.targetABI);
          j.attribute("functions", module.functions.size());
          j.attribute("globals", module.globals.size());
          j.attribute("direct_calls", module.directCalls.size());
          j.attribute("indirect_calls", module.indirectCalls.size());
        });
      }
    });

    j.attributeObject("symbols", [&] {
      auto writeSymbol = [&](const Symbol &symbol, bool isGlobal) {
        j.object([&] {
          j.attribute("name", symbol.name);
          j.attribute("linkage", symbol.linkage);
          j.attribute("visibility", symbol.visibility);
          if (!symbol.symVisibility.empty())
            j.attribute("sym_visibility", symbol.symVisibility);
          if (symbol.hasComdat)
            j.attribute("comdat", symbol.comdat);
          if (!symbol.aliasee.empty())
            j.attribute("aliasee", symbol.aliasee);
          if (symbol.isAlias)
            j.attribute("is_alias", true);
          if (!isGlobal && !symbol.type.empty())
            j.attribute("type", symbol.type);
          j.attribute("address_taken", symbol.addressTaken);
          j.attributeArray("address_taken_modules", [&] {
            for (size_t module : symbol.addressTakenModules)
              j.value(moduleId(module));
          });
          j.attribute("ops", symbol.ops);
          j.attribute("loops", symbol.loops);
          j.attribute("uses_local_state", symbol.usesLocalState);
          j.attribute("uses_tls", symbol.usesTLS);
          j.attribute("uses_guarded_static", symbol.usesGuardedStatic);
          j.attribute("uses_eh", symbol.usesEH);
          j.attribute("uses_varargs", symbol.usesVarArgs);
          j.attribute("no_inline", symbol.noInline);
          j.attribute("strong_definitions", symbol.strongDefinitions);
          j.attribute("weak_definitions", symbol.weakDefinitions);
          j.attribute("available_externally_definitions",
                      symbol.availableExternallyDefinitions);
          j.attributeArray("available_externally_modules", [&] {
            for (size_t module : symbol.availableExternallyModules)
              j.value(moduleId(module));
          });
          if (symbol.prevailingDefinition)
            j.attribute("prevailing_definition",
                        moduleId(*symbol.prevailingDefinition));
          if (symbol.optimizationDefinition)
            j.attribute("optimization_definition",
                        moduleId(*symbol.optimizationDefinition));
          j.attribute("cross_module_referenced", symbol.crossModuleReferenced);
          j.attribute("multiple_definitions", symbol.isAmbiguous());
          if (isGlobal) {
            j.attribute("constant", symbol.constant);
            j.attribute("written", symbol.written);
            j.attribute("escaped", symbol.escaped);
            j.attribute("function_targets_exact", symbol.functionTargetsExact);
          }
          j.attributeArray("definitions", [&] {
            for (size_t definition : symbol.definitions)
              j.value(moduleId(definition));
          });
          j.attributeArray("declarations", [&] {
            for (size_t declaration : symbol.declarations)
              j.value(moduleId(declaration));
          });
          if (!symbol.functionTargets.empty())
            j.attributeArray("function_targets", [&] {
              for (const std::string &target : symbol.functionTargets)
                j.value(target);
            });
          if (!symbol.functionTargetOrder.empty())
            j.attributeArray("function_target_order", [&] {
              for (const std::string &target : symbol.functionTargetOrder)
                j.value(target);
            });
          if (!symbol.vtableSlots.empty())
            j.attributeArray("vtable_slots", [&] {
              for (const std::vector<std::string> &group : symbol.vtableSlots) {
                j.array([&] {
                  for (const std::string &slot : group)
                    j.value(slot);
                });
              }
            });
        });
      };

      j.attributeArray("external_functions", [&] {
        for (const auto &entry : externalFunctions)
          writeSymbol(entry.second, /*isGlobal=*/false);
      });
      j.attributeArray("external_globals", [&] {
        for (const auto &entry : externalGlobals)
          writeSymbol(entry.second, /*isGlobal=*/true);
      });
      j.attributeArray("local_functions", [&] {
        for (size_t i = 0; i < modules.size(); ++i)
          for (const auto &entry : localFunctions[i]) {
            j.object([&] {
              j.attribute("module", moduleId(i));
              j.attribute("name", entry.second.name);
              j.attribute("linkage", entry.second.linkage);
              if (!entry.second.type.empty())
                j.attribute("type", entry.second.type);
              j.attribute("address_taken", entry.second.addressTaken);
              j.attribute("ops", entry.second.ops);
              j.attribute("loops", entry.second.loops);
            });
          }
      });
      j.attributeArray("local_globals", [&] {
        for (size_t i = 0; i < modules.size(); ++i)
          for (const auto &entry : localGlobals[i]) {
            j.object([&] {
              j.attribute("module", moduleId(i));
              j.attribute("name", entry.second.name);
              j.attribute("linkage", entry.second.linkage);
              j.attribute("constant", entry.second.constant);
              j.attribute("written", entry.second.written);
              j.attribute("escaped", entry.second.escaped);
              j.attribute("function_targets_exact",
                          entry.second.functionTargetsExact);
              j.attributeArray("function_targets", [&] {
                for (const std::string &target : entry.second.functionTargets)
                  j.value(target);
              });
              if (!entry.second.functionTargetOrder.empty())
                j.attributeArray("function_target_order", [&] {
                  for (const std::string &target :
                       entry.second.functionTargetOrder)
                    j.value(target);
                });
            });
          }
      });
    });

    struct ComdatGroup {
      std::string name;
      std::string comdat;
      bool impliedBySymbol = false;
      std::vector<std::pair<const Symbol *, bool>> members;
    };
    std::map<std::string, ComdatGroup> comdatGroups;
    auto addComdatSymbol = [&](const Symbol &symbol, bool isGlobal) {
      if (!symbol.hasComdat)
        return;
      // CIR currently prints C++ inline comdats without a group name. In that
      // case the symbol itself is the ODR unit; group its definitions by
      // symbol name instead of dropping the information.
      bool implied = symbol.comdat.empty();
      std::string key = implied
                            ? (isGlobal ? "global:" : "function:") + symbol.name
                            : "comdat:" + symbol.comdat;
      ComdatGroup &group = comdatGroups[key];
      if (group.name.empty()) {
        group.name = implied ? symbol.name : symbol.comdat;
        group.comdat = symbol.comdat;
        group.impliedBySymbol = implied;
      }
      group.members.push_back({&symbol, isGlobal});
    };
    for (const auto &entry : externalFunctions)
      addComdatSymbol(entry.second, false);
    for (const auto &entry : externalGlobals)
      addComdatSymbol(entry.second, true);

    j.attributeArray("comdat_groups", [&] {
      for (const auto &groupEntry : comdatGroups) {
        const ComdatGroup &group = groupEntry.second;
        j.object([&] {
          j.attribute("name", group.name);
          if (!group.comdat.empty())
            j.attribute("comdat", group.comdat);
          j.attribute("implied_by_symbol", group.impliedBySymbol);
          std::string representative;
          bool consistent = true;
          for (const auto &member : group.members) {
            const Symbol &symbol = *member.first;
            if (symbol.isAlias)
              continue;
            std::optional<size_t> definition = symbol.prevailingDefinition;
            if (!definition)
              definition = symbol.optimizationDefinition;
            if (definition) {
              std::string id = moduleId(*definition);
              if (representative.empty() || id < representative)
                representative = id;
            }
            if (!member.second) {
              std::string expectedFingerprint;
              for (const std::string &fingerprint :
                   symbol.definitionFingerprints) {
                if (fingerprint.empty())
                  continue;
                if (expectedFingerprint.empty())
                  expectedFingerprint = fingerprint;
                else if (fingerprint != expectedFingerprint)
                  consistent = false;
              }
            }
          }
          j.attribute("representative_module", representative);
          j.attribute("odr_consistent", consistent);
          j.attributeArray("members", [&] {
            for (const auto &member : group.members) {
              const Symbol &symbol = *member.first;
              j.object([&] {
                j.attribute("name", symbol.name);
                j.attribute("kind", member.second ? "global" : "function");
                j.attributeArray("definitions", [&] {
                  for (size_t i = 0; i < symbol.definitions.size(); ++i) {
                    j.object([&] {
                      j.attribute("module", moduleId(symbol.definitions[i]));
                      if (!member.second &&
                          i < symbol.definitionSignatures.size())
                        j.attribute("signature",
                                    symbol.definitionSignatures[i]);
                      if (!member.second &&
                          i < symbol.definitionFingerprints.size() &&
                          !symbol.definitionFingerprints[i].empty())
                        j.attribute("body_fingerprint",
                                    symbol.definitionFingerprints[i]);
                    });
                  }
                });
              });
            }
          });
        });
      }
    });

    j.attributeObject("call_graph", [&] {
      j.attributeArray("direct", [&] {
        for (const ResolvedDirect &edge : directEdges) {
          j.object([&] {
            j.attribute("caller_module", moduleId(edge.callerModule));
            j.attribute("caller", edge.caller);
            j.attribute("callee", edge.callee);
            if (edge.calleeModule)
              j.attribute("callee_module", moduleId(*edge.calleeModule));
            j.attribute("kind", edge.kind);
          });
        }
      });
      j.attributeArray("indirect", [&] {
        for (const ResolvedIndirect &edge : indirectEdges) {
          j.object([&] {
            j.attribute("caller_module", moduleId(edge.callerModule));
            j.attribute("caller", edge.caller);
            j.attribute("loc", edge.loc);
            j.attribute("call_id", edge.callId);
            j.attribute("resolved", edge.resolved);
            j.attribute("newly_resolved", edge.newlyResolved);
            j.attribute("targets_exact", edge.targetsExact);
            j.attribute("resolution", edge.resolution);
            j.attributeArray("targets", [&] {
              for (const TargetRef &target : edge.targets) {
                j.object([&] {
                  j.attribute("module", moduleId(target.module));
                  j.attribute("name", target.name);
                });
              }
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

    j.attributeArray("plans", [&] {
      for (const Plan &plan : plans) {
        j.object([&] {
          j.attribute("module", moduleId(plan.module));
          j.attributeArray("cross_module_direct_calls", [&] {
            for (size_t index : plan.crossModuleDirect) {
              const ResolvedDirect &edge = directEdges[index];
              j.object([&] {
                j.attribute("caller", edge.caller);
                j.attribute("callee", edge.callee);
                j.attribute("callee_module", moduleId(*edge.calleeModule));
              });
            }
          });
          j.attributeArray("inline_candidates", [&] {
            for (size_t index : plan.inlineCandidates) {
              const ResolvedDirect &edge = directEdges[index];
              if (!edge.calleeSymbol)
                continue;
              const Symbol &symbol = *edge.calleeSymbol;
              j.object([&] {
                j.attribute("callee", edge.callee);
                j.attribute("callee_module", moduleId(*edge.calleeModule));
                j.attribute("ops", symbol.ops);
                j.attribute("loops", symbol.loops);
                j.attribute("address_taken", symbol.addressTaken);
              });
            }
          });
          j.attribute("import_budget_used", plan.importBudgetUsed);
          j.attribute("import_cold_rejected", plan.importColdRejected);
          j.attributeArray("import_candidates", [&] {
            for (size_t index : plan.importCandidates) {
              const ResolvedDirect &edge = directEdges[index];
              if (!edge.calleeSymbol)
                continue;
              const Symbol &symbol = *edge.calleeSymbol;
              j.object([&] {
                j.attribute("caller", edge.caller);
                j.attribute("callee", edge.callee);
                if (edge.viaAlias)
                  j.attribute("import_name", edge.importCallee);
                if (edge.viaAlias)
                  j.attribute("aliasee", edge.importCallee);
                j.attribute("is_alias", edge.viaAlias);
                if (edge.calleeModule)
                  j.attribute("callee_module", moduleId(*edge.calleeModule));
                j.attribute("ops", symbol.ops);
                j.attribute("closure_ops",
                            importClosureOps(*edge.calleeModule,
                                             edge.importCallee.empty()
                                                 ? edge.callee
                                                 : edge.importCallee,
                                             &symbol));
                j.attribute("loops", symbol.loops);
                j.attribute("linkage", symbol.linkage);
                j.attribute("address_taken", symbol.addressTaken);
                j.attribute("uses_local_state", symbol.usesLocalState);
                j.attribute("uses_tls", symbol.usesTLS);
                j.attribute("uses_guarded_static", symbol.usesGuardedStatic);
                j.attribute("uses_eh", symbol.usesEH);
                j.attribute("uses_varargs", symbol.usesVarArgs);
                j.attribute("no_inline", symbol.noInline);
                if (!symbol.type.empty())
                  j.attribute("type", symbol.type);
                if (profileGuided) {
                  uint64_t calls = callCountOf(edge.callee);
                  if (calls == 0 && edge.importCallee != edge.callee)
                    calls = callCountOf(edge.importCallee);
                  j.attribute("calls", calls);
                  j.attribute("hot", calls > 0 && symbol.ops > InlineThreshold);
                }
                j.attribute("scc_rank", rankOf(edge.importCallee.empty()
                                                   ? edge.callee
                                                   : edge.importCallee));
              });
            }
          });
          j.attributeArray("import_rejections", [&] {
            for (const ImportRejection &rejection : plan.importRejections) {
              j.object([&] {
                j.attribute("callee", rejection.callee);
                j.attribute("callee_module", rejection.module);
                j.attribute("reason", rejection.reason);
              });
            }
          });
          j.attributeArray("internalize", [&] {
            for (const InternalizeCandidate &candidate : plan.internalize) {
              j.object([&] {
                j.attribute("name", candidate.name);
                j.attribute("kind", candidate.kind);
              });
            }
          });
          j.attributeArray("resolved_indirect_calls", [&] {
            for (size_t index : plan.resolvedIndirect) {
              const ResolvedIndirect &edge = indirectEdges[index];
              j.object([&] {
                j.attribute("caller", edge.caller);
                j.attribute("loc", edge.loc);
                j.attribute("call_id", edge.callId);
                j.attribute("newly_resolved", edge.newlyResolved);
                j.attribute("targets_exact", edge.targetsExact);
                j.attribute("resolution", edge.resolution);
                if (edge.targetsExact && edge.globalSources.size() == 1) {
                  const Symbol *table = nullptr;
                  const std::string &tableName = edge.globalSources.front();
                  auto &local = localGlobals[edge.callerModule];
                  auto localIt = local.find(tableName);
                  if (localIt != local.end()) {
                    table = &localIt->second;
                  } else {
                    auto external = externalGlobals.find(tableName);
                    if (external != externalGlobals.end())
                      table = &external->second;
                  }
                  if (table && !table->functionTargetOrder.empty()) {
                    j.attribute("ordered_global", tableName);
                    j.attributeArray("ordered_targets", [&] {
                      for (const std::string &target :
                           table->functionTargetOrder)
                        j.value(target);
                    });
                  }
                }
                j.attributeArray("targets", [&] {
                  for (const TargetRef &target : edge.targets) {
                    j.object([&] {
                      j.attribute("module", moduleId(target.module));
                      j.attribute("name", target.name);
                      const Symbol *symbol = nullptr;
                      auto external = externalFunctions.find(target.name);
                      if (external != externalFunctions.end()) {
                        symbol = &external->second;
                      } else {
                        auto &local = localFunctions[target.module];
                        auto it = local.find(target.name);
                        if (it != local.end())
                          symbol = &it->second;
                      }
                      if (symbol) {
                        j.attribute("linkage", symbol->linkage);
                        if (!symbol->type.empty())
                          j.attribute("type", symbol->type);
                      }
                    });
                  }
                });
              });
            }
          });
          j.attributeArray("promotion_candidates", [&] {
            for (const PromotionCandidate &promotion : plan.promotions) {
              const ResolvedIndirect &edge = indirectEdges[promotion.edge];
              j.object([&] {
                j.attribute("caller", edge.caller);
                j.attribute("call_id", edge.callId);
                j.attribute("virtual_record", edge.virtualRecord);
                j.attribute("virtual_slot", edge.virtualSlot);
                j.attribute("promotion", true);
                j.attribute("fallback", true);
                j.attribute("targets_exact", false);
                j.attributeArray("targets", [&] {
                  for (const TargetRef &target : promotion.targets) {
                    j.object([&] {
                      j.attribute("module", moduleId(target.module));
                      j.attribute("name", target.name);
                      const Symbol *symbol = nullptr;
                      auto external = externalFunctions.find(target.name);
                      if (external != externalFunctions.end()) {
                        symbol = &external->second;
                      } else {
                        auto &local = localFunctions[target.module];
                        auto it = local.find(target.name);
                        if (it != local.end())
                          symbol = &it->second;
                      }
                      if (symbol) {
                        j.attribute("linkage", symbol->linkage);
                        if (!symbol->type.empty())
                          j.attribute("type", symbol->type);
                      }
                    });
                  }
                });
              });
            }
          });
          j.attributeArray("unresolved_indirect_calls", [&] {
            for (size_t index : plan.unresolvedIndirect) {
              const ResolvedIndirect &edge = indirectEdges[index];
              j.object([&] {
                j.attribute("caller", edge.caller);
                j.attribute("loc", edge.loc);
                j.attribute("call_id", edge.callId);
                j.attribute("targets_exact", false);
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
          j.attributeArray("unresolved_external_calls", [&] {
            for (size_t index : plan.unresolvedExternal) {
              const ResolvedDirect &edge = directEdges[index];
              j.object([&] {
                j.attribute("caller", edge.caller);
                j.attribute("callee", edge.callee);
              });
            }
          });
        });
      }
    });
  });
  os.flush();

  if (Output.getValue().empty()) {
    outs() << jsonText << '\n';
  } else {
    std::error_code ec;
    raw_fd_ostream file(Output.getValue(), ec, sys::fs::OF_Text);
    if (ec) {
      errs() << "cir-lto-index: cannot open '" << Output.getValue()
             << "': " << ec.message() << "\n";
      return 1;
    }
    file << jsonText << '\n';
  }

  return 0;
}
