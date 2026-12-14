set(LLVM_LINK_COMPONENTS
  Support
  )

add_clang_tool(cir-lto-index
  cir-lto-index.cpp
)

target_link_libraries(cir-lto-index
  PRIVATE
  clangBasic
)
