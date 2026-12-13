# src/ir：C-- 的 LLVM 兼容 IR。
#
# 这一层是自包含的：不依赖 parse/ 与 backend/，只依赖标准库。
# 它产出的 .ll 必须能通过 llvm-as / opt -passes=verify / clang -x ir 的校验，
# 因此验证不靠自己写的 verifier，而是靠 LLVM 工具链。
add_library(cminus_ir STATIC
    Type.cpp
    Value.cpp
    Instruction.cpp
    DebugInfo.cpp
    Module.cpp
)

target_include_directories(cminus_ir PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/..)

if(CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
    target_compile_options(cminus_ir PRIVATE -Wall -Wextra)
endif()

# IR 冒烟测试：打印几段 IR。正式的 ctest 注册在 test/CMakeLists.txt
# （主工程没有 enable_testing，add_test 在这里不生效）。
add_executable(ir_smoke_test EXCLUDE_FROM_ALL
    ${CMAKE_CURRENT_SOURCE_DIR}/../../test/ir_smoke.cpp
)
target_link_libraries(ir_smoke_test PRIVATE cminus_ir)
