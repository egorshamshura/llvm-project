set(LLVM_LINK_COMPONENTS
  Support
  )

add_clang_tool(cir-lto
  cir-lto.cpp
)

target_link_libraries(cir-lto
  PRIVATE
  clangBasic
)
