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
    if(APPLE AND CMAKE_CXX_COMPILER_ID MATCHES "Clang")
        target_compile_options(${_rt_target} PRIVATE -fno-stack-check)
    endif()
    if(WIN32 AND CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
        # 自定义栈：禁用 chkstk 探测与栈 cookie（搬迁后 cookie 校验会 0xC0000409）。
        target_compile_options(${_rt_target} PRIVATE -fno-stack-check -fno-stack-protector)
    endif()
endfunction()
