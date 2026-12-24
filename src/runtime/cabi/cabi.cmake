# 运行时 C ABI 静态库 libcminus_rt.a。
# 由根 CMakeLists.txt 和 test/CMakeLists.txt 共用:
# 用法示例：include(<repo>/src/runtime/cabi/cabi.cmake)
# 用法示例：cminus_add_rt_library(<repo-root>)
function(cminus_add_rt_library root)
    set(_rt_target cminus_rt)
    if(ARGC GREATER 1)
        set(_rt_target "${ARGV1}")
    endif()
    find_package(Threads REQUIRED)
    set(_cminus_rt_sources
        "${root}/src/runtime/cabi/runtime_cabi.cpp"
        "${root}/src/runtime/cabi/runtime_async_defaults.cpp"
        "${root}/src/runtime/cabi/runtime_async_entry.cpp"
        "${root}/src/runtime/cabi/stack_switch_arm64_linux.cpp"
        "${root}/src/runtime/HeapTls.cpp"
    )
    # iOS 应用入口是 UIKit 的 main，不能再链 runtime_main.cpp 里的那个 main。
    if(CMINUS_RT_IOS_MAIN)
        list(APPEND _cminus_rt_sources "${root}/src/runtime/cabi/ios_main.mm")
    else()
        list(APPEND _cminus_rt_sources "${root}/src/runtime/cabi/runtime_main.cpp")
    endif()
    if(WIN32)
        list(APPEND _cminus_rt_sources "${root}/src/runtime/chkstk_win.cpp")
    endif()
    add_library(${_rt_target} STATIC ${_cminus_rt_sources})
    target_include_directories(${_rt_target} PUBLIC "${root}/src/runtime/cabi")
    target_link_libraries(${_rt_target} PUBLIC Threads::Threads)
    if(WIN32)
        target_link_libraries(${_rt_target} PUBLIC ws2_32 winmm ntdll)
    endif()
    set_target_properties(${_rt_target} PROPERTIES CXX_STANDARD 14 CXX_STANDARD_REQUIRED ON
                          OUTPUT_NAME cminus_rt)
    # 语言栈是自定义栈，Darwin/Windows 的原生栈探测会按 OS 栈假设越界探测。
    # 帧指针链用于栈复制后改写保存的 rbp，必须保留。
    target_compile_options(${_rt_target} PRIVATE -fno-omit-frame-pointer)
    # 与根/测试工程的 CMINUS_RUNTIME_SANITIZE 一致：运行时本身插桩，调用方
    # （测试可执行文件或生成程序）链接时也需要同一组 sanitizer 运行时。
    # 生成程序不走 CMake 链接，由编译器的 Linker 补参数；这里的 INTERFACE
    # 链接选项保证测试/工具可执行文件也能链接通过。
    if(CMINUS_RUNTIME_SANITIZE)
        target_compile_options(${_rt_target} PRIVATE
            -fsanitize=${CMINUS_RUNTIME_SANITIZE} -fno-omit-frame-pointer)
        target_link_options(${_rt_target} INTERFACE
            -fsanitize=${CMINUS_RUNTIME_SANITIZE})
    endif()
    if(APPLE AND CMAKE_CXX_COMPILER_ID MATCHES "Clang")
        target_compile_options(${_rt_target} PRIVATE -fno-stack-check)
    endif()
    if(WIN32 AND CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
        # 自定义栈：禁用 chkstk 探测与栈 cookie（搬迁后 cookie 校验会 0xC0000409）。
        target_compile_options(${_rt_target} PRIVATE -fno-stack-check -fno-stack-protector)
    endif()
endfunction()
