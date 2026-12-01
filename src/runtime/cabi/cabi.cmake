# 运行时 C ABI 静态库 libcminus_rt.a。
# 由根 CMakeLists.txt 和 test/CMakeLists.txt 共用:
# 用法示例：include(<repo>/src/runtime/cabi/cabi.cmake)
# 用法示例：cminus_add_rt_library(<repo-root>)
function(cminus_add_rt_library root)
    find_package(Threads REQUIRED)
    add_library(cminus_rt STATIC
        "${root}/src/runtime/cabi/runtime_cabi.cpp"
        "${root}/src/runtime/cabi/runtime_main.cpp"
    )
    target_include_directories(cminus_rt PUBLIC "${root}/src/runtime/cabi")
    target_link_libraries(cminus_rt PUBLIC Threads::Threads)
    set_target_properties(cminus_rt PROPERTIES CXX_STANDARD 14 CXX_STANDARD_REQUIRED ON
                          OUTPUT_NAME cminus_rt)
    # 语言栈是自定义栈，Darwin 的原生栈探测会按 pthread 栈假设越界探测。
    # 帧指针链用于栈复制后改写保存的 rbp，必须保留。
    target_compile_options(cminus_rt PRIVATE -fno-omit-frame-pointer)
    if(APPLE AND CMAKE_CXX_COMPILER_ID MATCHES "Clang")
        target_compile_options(cminus_rt PRIVATE -fno-stack-check)
    endif()
endfunction()
