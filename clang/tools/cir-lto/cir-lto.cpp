//===- cir-lto.cpp - CIR ThinLTO-style driver -----------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// A small standalone driver for the CIR cross-module pipeline. It takes CIR
// modules as input, emits summaries, builds an index, applies devirtualization,
// optionally imports/inlines and internalizes, lowers every module to an
// object, and links the result. Per-module stages run in parallel and summary
// / object artifacts are content-addressed in a cache.
//
// The driver intentionally shells out to `cir-opt`, `cir-lto-index`, and
// `clang` so it exercises the same tool boundaries as the experiment harness.
//
//===----------------------------------------------------------------------===//

#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/Support/CommandLine.h"
#include "llvm/Support/FileSystem.h"
#include "llvm/Support/JSON.h"
#include "llvm/Support/MemoryBuffer.h"
#include "llvm/Support/Path.h"
#include "llvm/Support/Program.h"
#include "llvm/Support/SHA1.h"
#include "llvm/Support/ThreadPool.h"
#include "llvm/Support/Threading.h"
#include "llvm/Support/raw_ostream.h"

#include <algorithm>
#include <atomic>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

using namespace llvm;

static cl::opt<std::string> Output("o", cl::desc("Output executable"),
                                   cl::init(""));
static cl::opt<std::string> OutDir("out-dir",
                                   cl::desc("Directory for intermediate files"),
                                   cl::init(""));
static cl::opt<std::string> ClangPath("clang", cl::desc("Path to clang"),
                                      cl::init(""));
static cl::opt<std::string> CirOptPath("cir-opt", cl::desc("Path to cir-opt"),
                                       cl::init(""));
static cl::opt<std::string>
    IndexPath("cir-lto-index", cl::desc("Path to cir-lto-index"), cl::init(""));
static cl::opt<std::string> CacheDir("cache-dir",
                                     cl::desc("Content-addressed cache dir"),
                                     cl::init(""));
static cl::opt<bool> NoCache("no-cache", cl::desc("Disable the artifact cache"),
                             cl::init(false));
static cl::opt<unsigned>
    Jobs("jobs", cl::desc("Parallel backend jobs (0=auto)"), cl::init(0));
static cl::opt<bool> Import("import",
                            cl::desc("Enable cross-module import/inlining"),
                            cl::init(false));
static cl::opt<std::string> ImportMode("import-mode", cl::init("profit"),
                                       cl::desc("Import profitability mode"));
static cl::opt<unsigned> InlineThreshold("inline-threshold", cl::init(40));
static cl::opt<unsigned> HotInlineThreshold("hot-inline-threshold",
                                            cl::init(0));
static cl::opt<unsigned> HotClosureBudget("hot-closure-budget", cl::init(1000));
static cl::opt<int> InliningThreshold(
    "inlining-threshold",
    cl::desc("MLIR inlining threshold (-1 = unlimited)"), cl::init(100));
static cl::opt<unsigned> ImportBudget("import-budget", cl::init(5000));
static cl::opt<unsigned> ImportMaxClosureOps("import-max-closure-ops",
                                             cl::init(200));
static cl::opt<unsigned> ImportMinCalls("import-min-calls", cl::init(1000));
static cl::opt<int> GuardedTargets("max-guarded-targets", cl::init(-1),
                                   cl::desc("0 = unlimited, -1 = auto"));
static cl::opt<std::string> Profile("profile",
                                    cl::desc("JSON hotness profile"));
static cl::opt<bool> PromoteVirtual("promote-virtual", cl::init(false));
static cl::opt<unsigned> MaxPromotionTargets("max-promotion-targets",
                                             cl::init(1));
static cl::list<std::string> EmitArgs("clang-arg",
                                      cl::desc("Extra clang -cc1 argument"));
static cl::list<std::string> LinkArgs("link-arg",
                                      cl::desc("Extra linker argument"));
static cl::opt<bool> Verbose("v", cl::desc("Print every command"));
static cl::opt<std::string> ReportPath("report",
                                       cl::desc("Write a JSON report"));
static cl::opt<bool> EmitObjectsOnly(
    "emit-objects-only",
    cl::desc("Stop after lowering each module to an object file"));
static cl::list<std::string> ObjectOutputs(
    "object-output",
    cl::desc("Write the object for the corresponding input to this path "
             "(requires --emit-objects-only)"));
static cl::opt<bool> Cleanup("cleanup",
                             cl::desc("Remove --out-dir after a successful run"),
                             cl::init(false));
static cl::list<std::string> ClangFlags(
    "clang-flag", cl::desc("Extra clang driver flag for object lowering"));
static cl::list<std::string> Inputs(cl::Positional, cl::OneOrMore,
                                    cl::desc("<module.cir>..."));

namespace {

struct Module {
  std::string input;
  std::string label;
  std::string dir;
  std::string cir;
  std::string initialSummary;
  std::string applied;
  std::string applyStats;
  std::string afterApplySummary;
  std::string imported;
  std::string importStats;
  std::string inlined;
  std::string afterInlineSummary;
  std::string postApplied;
  std::string postApplyStats;
  std::string internalized;
  std::string internalizeStats;
  std::string finalCir;
  std::string summaryFinal;
  std::string object;
  std::string objectOutput;
  bool hasImportCandidates = false;
  bool summaryCacheHit = false;
  bool objectCacheHit = false;
};

struct Context {
  std::string clang;
  std::string cirOpt;
  std::string index;
  std::string outDir;
  std::string cirDir;
  std::string cacheDir;
  bool cache = false;
  unsigned jobs = 1;
  int guardedTargets = 1;
  mutable std::atomic<unsigned> summaryHits{0};
  mutable std::atomic<unsigned> summaryMisses{0};
  mutable std::atomic<unsigned> objectHits{0};
  mutable std::atomic<unsigned> objectMisses{0};
};

std::string pathJoin(StringRef a, StringRef b) {
  SmallString<256> p(a);
  sys::path::append(p, b);
  return p.str().str();
}

bool ensureDir(StringRef path, std::string &error) {
  std::error_code ec = sys::fs::create_directories(path);
  if (ec) {
    error = "cannot create directory '" + path.str() + "': " + ec.message();
    return false;
  }
  return true;
}

bool readFile(StringRef path, std::string &contents, std::string &error) {
  auto buffer = MemoryBuffer::getFile(path);
  if (!buffer) {
    error = "cannot read '" + path.str() + "': " + buffer.getError().message();
    return false;
  }
  contents = (*buffer)->getBuffer().str();
  return true;
}

bool writeFile(StringRef path, StringRef contents, std::string &error) {
  std::error_code ec;
  raw_fd_ostream stream(path, ec, sys::fs::OF_Text);
  if (ec) {
    error = "cannot write '" + path.str() + "': " + ec.message();
    return false;
  }
  stream << contents;
  return true;
}

bool copyFile(StringRef from, StringRef to, std::string &error) {
  if (from == to)
    return true;
  sys::fs::remove(to);
  std::error_code ec = sys::fs::copy_file(from, to);
  if (ec) {
    error = "cannot copy '" + from.str() + "' to '" + to.str() +
            "': " + ec.message();
    return false;
  }
  return true;
}

std::string hashText(StringRef text) {
  auto data = ArrayRef<uint8_t>(reinterpret_cast<const uint8_t *>(text.data()),
                                text.size());
  return toHex(SHA1::hash(data), /*LowerCase=*/true);
}

bool runCommand(ArrayRef<std::string> args, StringRef label,
                std::string &error) {
  if (args.empty()) {
    error = label.str() + ": empty command";
    return false;
  }
  if (Verbose) {
    errs() << label << ":";
    for (const std::string &arg : args)
      errs() << ' ' << arg;
    errs() << '\n';
  }
  SmallVector<StringRef, 16> argv;
  for (const std::string &arg : args)
    argv.push_back(arg);
  std::string execError;
  int rc =
      sys::ExecuteAndWait(argv[0], argv, std::nullopt, {}, 0, 0, &execError);
  if (rc != 0) {
    error = label.str() + ": command failed";
    if (!execError.empty())
      error += " (" + execError + ")";
    return false;
  }
  return true;
}

bool runCirOpt(const Context &ctx, ArrayRef<std::string> args, StringRef label,
               std::string &error) {
  std::vector<std::string> command;
  command.push_back(ctx.cirOpt);
  for (const std::string &arg : args)
    command.push_back(arg);
  return runCommand(command, label, error);
}

template <typename Fn>
bool parallelFor(std::vector<Module> &modules, unsigned jobs, Fn fn) {
  if (jobs <= 1) {
    for (Module &module : modules)
      if (!fn(module))
        return false;
    return true;
  }
  StdThreadPool pool;
  std::atomic<bool> ok{true};
  for (Module &module : modules)
    pool.async([&, ptr = &module] {
      if (!fn(*ptr))
        ok = false;
    });
  pool.wait();
  return ok.load();
}

bool emitSummary(const Context &ctx, Module &module, StringRef inputCir,
                 StringRef summary, StringRef tag) {
  std::string error;
  std::string cirText;
  if (!readFile(inputCir, cirText, error)) {
    errs() << "cir-lto: " << error << '\n';
    return false;
  }
  std::string cacheKey =
      hashText(cirText + "cir-lto-summary-v1:" + ctx.clang + ":" + ctx.cirOpt);
  if (ctx.cache) {
    std::string cached = pathJoin(ctx.cacheDir, "summary");
    cached = pathJoin(cached, cacheKey);
    std::string cachedSummary = pathJoin(cached, "summary.json");
    if (sys::fs::exists(cachedSummary)) {
      if (!copyFile(cachedSummary, summary, error)) {
        errs() << "cir-lto: " << error << '\n';
        return false;
      }
      ++ctx.summaryHits;
      module.summaryCacheHit = true;
      return true;
    }
    if (!ensureDir(cached, error)) {
      errs() << "cir-lto: " << error << '\n';
      return false;
    }
  }
  ++ctx.summaryMisses;
  if (!runCirOpt(ctx,
                 {inputCir.str(), "--cir-emit-summary=output=" + summary.str(),
                  "-o", "/dev/null"},
                 module.label + ":" + tag.str(), error)) {
    errs() << "cir-lto: " << module.label << ": " << error << '\n';
    return false;
  }
  if (ctx.cache) {
    std::string cached = pathJoin(ctx.cacheDir, "summary");
    cached = pathJoin(cached, cacheKey);
    std::string cachedSummary = pathJoin(cached, "summary.json");
    if (!copyFile(summary, cachedSummary, error)) {
      errs() << "cir-lto: " << error << '\n';
      return false;
    }
  }
  return true;
}

bool buildIndex(const Context &ctx, ArrayRef<std::string> summaries,
                StringRef indexPath, StringRef tag, std::string &error) {
  std::vector<std::string> command;
  command.push_back(ctx.index);
  command.push_back("--inline-threshold=" + std::to_string(InlineThreshold));
  command.push_back("--import-budget=" + std::to_string(ImportBudget));
  command.push_back("--import-mode=" + ImportMode);
  command.push_back("--import-max-closure-ops=" +
                    std::to_string(ImportMaxClosureOps));
  command.push_back("--import-min-calls=" + std::to_string(ImportMinCalls));
  if (HotInlineThreshold) {
    command.push_back("--hot-inline-threshold=" +
                      std::to_string(HotInlineThreshold));
    command.push_back("--hot-closure-budget=" +
                      std::to_string(HotClosureBudget));
  }
  if (!Profile.empty())
    command.push_back("--profile=" + Profile);
  if (PromoteVirtual) {
    command.push_back("--promote-virtual");
    command.push_back("--max-promotion-targets=" +
                      std::to_string(MaxPromotionTargets));
  }
  for (const std::string &summary : summaries)
    command.push_back(summary);
  command.push_back("-o");
  command.push_back(indexPath.str());
  return runCommand(command, tag, error);
}

bool readImportCandidates(StringRef indexPath, std::vector<Module> &modules,
                          std::string &error) {
  std::string text;
  if (!readFile(indexPath, text, error))
    return false;
  Expected<json::Value> parsed = json::parse(text);
  if (!parsed) {
    error = "cannot parse index: " + toString(parsed.takeError());
    return false;
  }
  const json::Object *root = parsed->getAsObject();
  if (!root) {
    error = "index is not a JSON object";
    return false;
  }
  std::map<std::string, bool> hasCandidates;
  if (const json::Array *plans = root->getArray("plans"))
    for (const json::Value &planValue : *plans) {
      const json::Object *plan = planValue.getAsObject();
      if (!plan)
        continue;
      std::string module = plan->getString("module").value_or("").str();
      const json::Array *candidates = plan->getArray("import_candidates");
      hasCandidates[module] = candidates && !candidates->empty();
    }
  for (Module &module : modules)
    module.hasImportCandidates = hasCandidates[module.label];
  return true;
}

bool applyIndex(const Context &ctx, Module &module, StringRef index,
                StringRef input, StringRef output, StringRef stats) {
  std::string options = "index=" + index.str() + " module=" + module.label +
                        " stats=" + stats.str();
  if (ctx.guardedTargets > 0)
    options += " max-guarded-targets=" + std::to_string(ctx.guardedTargets);
  std::string error;
  if (!runCirOpt(
          ctx,
          {input.str(), "--cir-apply-index=" + options, "-o", output.str()},
          module.label + ":apply", error)) {
    errs() << "cir-lto: " << error << '\n';
    return false;
  }
  if (!runCirOpt(ctx, {output.str(), "-o", "/dev/null"},
                 module.label + ":apply-verify", error)) {
    errs() << "cir-lto: " << error << '\n';
    return false;
  }
  return true;
}

bool importAndInline(const Context &ctx, Module &module, StringRef index) {
  std::string error;
  std::string importOptions =
      "index=" + index.str() + " module=" + module.label +
      " cir-dir=" + ctx.cirDir + " stats=" + module.importStats;
  if (!runCirOpt(ctx,
                 {module.applied, "--cir-import-index=" + importOptions, "-o",
                  module.imported},
                 module.label + ":import", error)) {
    errs() << "cir-lto: " << error << '\n';
    return false;
  }
  std::vector<std::string> inlineArgs = {module.imported,
                                         "--cir-flatten-cfg",
                                         "--cir-goto-solver"};
  if (InliningThreshold < 0)
    inlineArgs.push_back("--inline");
  else
    inlineArgs.push_back("--inline=inlining-threshold=" +
                         std::to_string(InliningThreshold));
  inlineArgs.push_back("--symbol-dce");
  inlineArgs.push_back("-o");
  inlineArgs.push_back(module.inlined);
  if (!runCirOpt(ctx, inlineArgs, module.label + ":inline", error)) {
    errs() << "cir-lto: " << error << '\n';
    return false;
  }
  if (!runCirOpt(ctx, {module.inlined, "-o", "/dev/null"},
                 module.label + ":inline-verify", error)) {
    errs() << "cir-lto: " << error << '\n';
    return false;
  }
  return true;
}

bool emitObject(const Context &ctx, Module &module) {
  std::string error;
  std::string cirText;
  if (!readFile(module.finalCir, cirText, error)) {
    errs() << "cir-lto: " << error << '\n';
    return false;
  }
  std::string keyMaterial = cirText + "cir-lto-object-v2:" + ctx.clang;
  for (const std::string &arg : EmitArgs)
    keyMaterial += ":arg:" + arg;
  for (const std::string &arg : ClangFlags)
    keyMaterial += ":flag:" + arg;
  std::string cacheKey = hashText(keyMaterial);
  auto finishObject = [&]() -> bool {
    if (!module.objectOutput.empty() &&
        module.objectOutput != module.object &&
        !copyFile(module.object, module.objectOutput, error)) {
      errs() << "cir-lto: " << error << '\n';
      return false;
    }
    return true;
  };
  if (ctx.cache) {
    std::string cached = pathJoin(ctx.cacheDir, "object");
    cached = pathJoin(cached, cacheKey);
    std::string cachedObject = pathJoin(cached, "module.o");
    if (sys::fs::exists(cachedObject)) {
      if (!copyFile(cachedObject, module.object, error)) {
        errs() << "cir-lto: " << error << '\n';
        return false;
      }
      ++ctx.objectHits;
      module.objectCacheHit = true;
      return finishObject();
    }
    if (!ensureDir(cached, error)) {
      errs() << "cir-lto: " << error << '\n';
      return false;
    }
  }
  ++ctx.objectMisses;
  std::vector<std::string> command = {ctx.clang, "-fno-color-diagnostics",
                                      "-fclangir", "-c"};
  bool hasOptLevel = false;
  for (const std::string &arg : ClangFlags) {
    if (StringRef(arg).starts_with("-O"))
      hasOptLevel = true;
    command.push_back(arg);
  }
  for (const std::string &arg : EmitArgs) {
    if (StringRef(arg).starts_with("-O"))
      hasOptLevel = true;
    command.push_back(arg);
  }
  // Preserve the old standalone driver's default optimization level when no
  // explicit -O flag was supplied.
  if (!hasOptLevel)
    command.push_back("-O2");
  command.push_back(module.finalCir);
  command.push_back("-o");
  command.push_back(module.object);
  if (!runCommand(command, module.label + ":emit-obj", error)) {
    errs() << "cir-lto: " << error << '\n';
    return false;
  }
  if (ctx.cache) {
    std::string cached = pathJoin(ctx.cacheDir, "object");
    cached = pathJoin(cached, cacheKey);
    std::string cachedObject = pathJoin(cached, "module.o");
    if (!copyFile(module.object, cachedObject, error)) {
      errs() << "cir-lto: " << error << '\n';
      return false;
    }
  }
  return finishObject();
}

bool prepareModule(Module &module, const Context &ctx) {
  std::string error;
  module.dir = pathJoin(ctx.outDir, module.label);
  if (!ensureDir(module.dir, error))
    return false;
  auto p = [&](StringRef sub, StringRef file) {
    std::string dir = pathJoin(module.dir, sub);
    std::string ignored;
    ensureDir(dir, ignored);
    return pathJoin(dir, file);
  };
  module.initialSummary =
      p("summaries/initial", module.label + ".summary.json");
  module.applied = p("apply/initial", module.label + ".cir");
  module.applyStats = p("apply/initial", module.label + ".json");
  module.afterApplySummary =
      p("summaries/after_apply", module.label + ".summary.json");
  module.imported = p("import", module.label + ".cir");
  module.importStats = p("import", module.label + ".json");
  module.inlined = p("inline", module.label + ".cir");
  module.afterInlineSummary =
      p("summaries/after_inline", module.label + ".summary.json");
  module.postApplied = p("apply/post", module.label + ".cir");
  module.postApplyStats = p("apply/post", module.label + ".json");
  module.internalized = p("internalize", module.label + ".cir");
  module.internalizeStats = p("internalize", module.label + ".json");
  module.finalCir = p("final", module.label + ".cir");
  module.summaryFinal = p("summaries/final", module.label + ".summary.json");
  module.object = p("objects", module.label + ".o");
  module.cir = pathJoin(ctx.cirDir, module.label + ".cir");
  if (!copyFile(module.input, module.cir, error)) {
    errs() << "cir-lto: " << error << '\n';
    return false;
  }
  return true;
}

bool writeReport(const Context &ctx, ArrayRef<Module> modules,
                 StringRef output) {
  std::string text;
  raw_string_ostream os(text);
  json::OStream j(os, 2);
  j.object([&] {
    j.attribute("schema", "cir-lto-driver");
    j.attribute("schema_version", 1);
    j.attribute("import_enabled", static_cast<bool>(Import));
    j.attribute("import_mode", ImportMode);
    j.attribute("jobs", ctx.jobs);
    j.attributeObject("cache", [&] {
      j.attribute("enabled", ctx.cache);
      j.attribute("summary_hits", ctx.summaryHits.load());
      j.attribute("summary_misses", ctx.summaryMisses.load());
      j.attribute("object_hits", ctx.objectHits.load());
      j.attribute("object_misses", ctx.objectMisses.load());
    });
    j.attributeArray("modules", [&] {
      for (const Module &module : modules)
        j.object([&] {
          j.attribute("label", module.label);
          j.attribute("input", module.input);
          j.attribute("import_candidates", module.hasImportCandidates);
          j.attribute("summary_cache_hit", module.summaryCacheHit);
          j.attribute("object_cache_hit", module.objectCacheHit);
          j.attribute("object", module.object);
        });
    });
    if (!output.empty())
      j.attribute("output", output);
  });
  os.flush();
  std::string error;
  if (!writeFile(ReportPath, text, error)) {
    errs() << "cir-lto: " << error << '\n';
    return false;
  }
  return true;
}

} // namespace

int main(int argc, char **argv) {
  cl::ParseCommandLineOptions(argc, argv, "CIR ThinLTO-style driver\n");

  std::string executableDir;
  {
    std::string executable = sys::fs::getMainExecutable(argv[0], nullptr);
    executableDir = sys::path::parent_path(executable).str();
  }
  Context ctx;
  ctx.clang = ClangPath.empty() ? pathJoin(executableDir, "clang") : ClangPath;
  ctx.cirOpt =
      CirOptPath.empty() ? pathJoin(executableDir, "cir-opt") : CirOptPath;
  ctx.index =
      IndexPath.empty() ? pathJoin(executableDir, "cir-lto-index") : IndexPath;
  ctx.outDir = OutDir.empty() ? "cir-lto.out" : OutDir.getValue();
  if (sys::fs::exists(ctx.outDir) && !sys::fs::is_directory(ctx.outDir)) {
    errs() << "cir-lto: --out-dir is not a directory: " << ctx.outDir << '\n';
    return 1;
  }
  ctx.cirDir = pathJoin(ctx.outDir, "cir");
  ctx.cache = !NoCache;
  ctx.cacheDir = CacheDir.empty() ? pathJoin(ctx.outDir, "cache") : CacheDir;
  ctx.jobs = Jobs == 0
                 ? std::max(1u, hardware_concurrency().compute_thread_count())
                 : Jobs;
  if (GuardedTargets < -1) {
    errs() << "cir-lto: --max-guarded-targets must be >= -1\n";
    return 1;
  }
  ctx.guardedTargets = GuardedTargets >= 0 ? GuardedTargets : (Import ? 0 : 1);

  std::string error;
  if (!ensureDir(ctx.outDir, error) || !ensureDir(ctx.cirDir, error) ||
      (ctx.cache && !ensureDir(ctx.cacheDir, error))) {
    errs() << "cir-lto: " << error << '\n';
    return 1;
  }
  for (const std::string &tool : {ctx.clang, ctx.cirOpt, ctx.index}) {
    if (!sys::fs::exists(tool) || !sys::fs::can_execute(tool)) {
      errs() << "cir-lto: tool not found or not executable: " << tool << '\n';
      return 1;
    }
  }

  std::vector<Module> modules;
  std::map<std::string, bool> labels;
  for (const std::string &input : Inputs) {
    if (!sys::fs::exists(input)) {
      errs() << "cir-lto: input not found: " << input << '\n';
      return 1;
    }
    Module module;
    module.input = input;
    module.label = sys::path::stem(sys::path::filename(input)).str();
    if (module.label.empty() || !labels.emplace(module.label, true).second) {
      errs() << "cir-lto: duplicate or empty module label for " << input
             << '\n';
      return 1;
    }
    modules.push_back(std::move(module));
  }
  if (!ObjectOutputs.empty()) {
    if (!EmitObjectsOnly) {
      errs() << "cir-lto: --object-output requires --emit-objects-only\n";
      return 1;
    }
    if (ObjectOutputs.size() != modules.size()) {
      errs() << "cir-lto: expected " << modules.size()
             << " --object-output value(s), got " << ObjectOutputs.size()
             << '\n';
      return 1;
    }
    for (size_t i = 0; i < modules.size(); ++i)
      modules[i].objectOutput = ObjectOutputs[i];
  }

  bool ok = parallelFor(modules, ctx.jobs, [&](Module &module) {
    return prepareModule(module, ctx);
  });
  if (!ok)
    return 1;

  // Initial summaries and index.
  ok = parallelFor(modules, ctx.jobs, [&](Module &module) {
    return emitSummary(ctx, module, module.cir, module.initialSummary,
                       "summary-initial");
  });
  if (!ok)
    return 1;
  std::vector<std::string> initialSummaries;
  for (const Module &module : modules)
    initialSummaries.push_back(module.initialSummary);
  std::string initialIndex = pathJoin(ctx.outDir, "index.initial.json");
  if (!buildIndex(ctx, initialSummaries, initialIndex, "index-initial",
                  error)) {
    errs() << "cir-lto: " << error << '\n';
    return 1;
  }

  // Devirtualize, then recompute summaries and the index for import decisions.
  ok = parallelFor(modules, ctx.jobs, [&](Module &module) {
    return applyIndex(ctx, module, initialIndex, module.cir, module.applied,
                      module.applyStats);
  });
  if (!ok)
    return 1;
  ok = parallelFor(modules, ctx.jobs, [&](Module &module) {
    return emitSummary(ctx, module, module.applied, module.afterApplySummary,
                       "summary-after-apply");
  });
  if (!ok)
    return 1;
  std::vector<std::string> afterApplySummaries;
  for (const Module &module : modules)
    afterApplySummaries.push_back(module.afterApplySummary);
  std::string afterApplyIndex = pathJoin(ctx.outDir, "index.after_apply.json");
  if (!buildIndex(ctx, afterApplySummaries, afterApplyIndex,
                  "index-after-apply", error) ||
      !readImportCandidates(afterApplyIndex, modules, error)) {
    errs() << "cir-lto: " << error << '\n';
    return 1;
  }

  // Import/inline only for modules with candidates. Modules without
  // candidates keep the applied CIR.
  ok = parallelFor(modules, ctx.jobs, [&](Module &module) {
    if (!Import || !module.hasImportCandidates) {
      module.inlined = module.applied;
      return true;
    }
    return importAndInline(ctx, module, afterApplyIndex);
  });
  if (!ok)
    return 1;

  // Recompute the post-inline graph, apply the second index, internalize and
  // clean up.
  ok = parallelFor(modules, ctx.jobs, [&](Module &module) {
    return emitSummary(ctx, module, module.inlined, module.afterInlineSummary,
                       "summary-after-inline");
  });
  if (!ok)
    return 1;
  std::vector<std::string> afterInlineSummaries;
  for (const Module &module : modules)
    afterInlineSummaries.push_back(module.afterInlineSummary);
  std::string postIndex = pathJoin(ctx.outDir, "index.post.json");
  if (!buildIndex(ctx, afterInlineSummaries, postIndex, "index-post", error)) {
    errs() << "cir-lto: " << error << '\n';
    return 1;
  }
  ok = parallelFor(modules, ctx.jobs, [&](Module &module) {
    return applyIndex(ctx, module, postIndex, module.inlined,
                      module.postApplied, module.postApplyStats);
  });
  if (!ok)
    return 1;

  ok = parallelFor(modules, ctx.jobs, [&](Module &module) {
    std::string err;
    std::string options = "index=" + postIndex + " module=" + module.label +
                          " stats=" + module.internalizeStats;
    if (!runCirOpt(ctx,
                   {module.postApplied, "--cir-internalize-index=" + options,
                    "-o", module.internalized},
                   module.label + ":internalize", err)) {
      errs() << "cir-lto: " << err << '\n';
      return false;
    }
    if (!runCirOpt(ctx,
                   {module.internalized, "--cir-simplify", "--cir-canonicalize",
                    "--cir-hoist-allocas", "-o", module.finalCir},
                   module.label + ":cleanup", err)) {
      errs() << "cir-lto: " << err << '\n';
      return false;
    }
    if (!runCirOpt(ctx, {module.finalCir, "-o", "/dev/null"},
                   module.label + ":cleanup-verify", err)) {
      errs() << "cir-lto: " << err << '\n';
      return false;
    }
    return emitSummary(ctx, module, module.finalCir, module.summaryFinal,
                       "summary-final");
  });
  if (!ok)
    return 1;

  ok = parallelFor(modules, ctx.jobs,
                   [&](Module &module) { return emitObject(ctx, module); });
  if (!ok)
    return 1;

  if (EmitObjectsOnly) {
    if (Verbose) {
      errs() << "cir-lto: " << modules.size() << " module(s), cache summary "
             << ctx.summaryHits << " hit(s) / " << ctx.summaryMisses
             << " miss(es), object " << ctx.objectHits << " hit(s) / "
             << ctx.objectMisses << " miss(es)\n";
    }
    if (!ReportPath.empty() && !writeReport(ctx, modules, Output))
      return 1;
    if (Cleanup)
      sys::fs::remove_directories(ctx.outDir, /*IgnoreErrors=*/true);
    return 0;
  }

  std::string finalOutput =
      Output.empty() ? pathJoin(ctx.outDir, "a.out") : Output;
  std::string outputDir = sys::path::parent_path(finalOutput).str();
  if (!outputDir.empty() && !ensureDir(outputDir, error)) {
    errs() << "cir-lto: " << error << '\n';
    return 1;
  }
  std::vector<std::string> linkCommand = {ctx.clang, "-fno-color-diagnostics"};
  for (const Module &module : modules)
    linkCommand.push_back(module.object);
  for (const std::string &arg : LinkArgs)
    linkCommand.push_back(arg);
  linkCommand.push_back("-o");
  linkCommand.push_back(finalOutput);
  if (!runCommand(linkCommand, "link", error)) {
    errs() << "cir-lto: " << error << '\n';
    return 1;
  }

  if (Verbose) {
    errs() << "cir-lto: " << modules.size() << " module(s), cache summary "
           << ctx.summaryHits << " hit(s) / " << ctx.summaryMisses
           << " miss(es), object " << ctx.objectHits << " hit(s) / "
           << ctx.objectMisses << " miss(es)\n";
  }
  if (!ReportPath.empty() && !writeReport(ctx, modules, finalOutput))
    return 1;
  if (Cleanup)
    sys::fs::remove_directories(ctx.outDir, /*IgnoreErrors=*/true);
  return 0;
}
