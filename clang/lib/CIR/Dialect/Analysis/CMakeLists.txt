add_clang_library(MLIRCIRAnalysis
  CIRAliasAnalysis.cpp
  CIRBasicAliasAnalysis.cpp
  CIRBottleneckReport.cpp
  CIREmitSummary.cpp
  CIRConstantFolding.cpp
  CIRFunctionExitAnalysis.cpp
  CIRPointsToAnalysis.cpp

  DEPENDS
  mlir-headers
  MLIRCIRPassIncGen

  LINK_LIBS PUBLIC
  clangBasic
  MLIRCIR
  MLIRIR
  MLIRAnalysisBase
  MLIRControlFlowInterfaces
  MLIRPass
  MLIRSideEffectInterfaces
  LLVMSupport
)
