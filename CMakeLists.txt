cmake_minimum_required(VERSION 3.29)
# 正式发布构建。测试请用独立目录:
#   cmake -B build-test -S test && cmake --build build-test && ctest --test-dir build-test
project(c--)

# ---------------------------------------------------------------------------
# 系统链接依赖检查。编译出的 c-- 生成可执行文件时调用系统链接器：
#   macOS: xcrun（SDK 路径与版本）及 ld
#   Linux: cc 及 ld（cc 再调用 ld，并链接 libstdc++、pthread 和 libm）
# 缺失时在配置阶段停止并给出安装方法，避免构建完成之后才发现无法链接。
# Windows 主机上的程序链接尚未实现，这里不要求 ld 或 xcrun；
# 编译器本身的 C++ 工具链由 project() 检查。
# ---------------------------------------------------------------------------

# 找不到时清掉缓存里的 NOTFOUND，安装之后重新配置才能再次搜索。
function(cminus_require_program out_var name)
    find_program(${out_var} ${name})
    if(NOT ${out_var})
        unset(${out_var} CACHE)
        set(${out_var} "" PARENT_SCOPE)
    else()
        set(${out_var} "${${out_var}}" PARENT_SCOPE)
    endif()
endfunction()

if(APPLE)
    cminus_require_program(CMINUS_XCRUN xcrun)
    cminus_require_program(CMINUS_HOST_LD ld)
    set(CMINUS_MACOS_SDK "")
    set(CMINUS_MACOS_SDK_VERSION "")
    if(CMINUS_XCRUN)
        execute_process(
            COMMAND "${CMINUS_XCRUN}" --sdk macosx --show-sdk-path
            OUTPUT_VARIABLE CMINUS_MACOS_SDK
            ERROR_VARIABLE CMINUS_XCRUN_SDK_ERR
            OUTPUT_STRIP_TRAILING_WHITESPACE
            ERROR_STRIP_TRAILING_WHITESPACE
            RESULT_VARIABLE CMINUS_XCRUN_SDK_RC)
        execute_process(
            COMMAND "${CMINUS_XCRUN}" --sdk macosx --show-sdk-version
            OUTPUT_VARIABLE CMINUS_MACOS_SDK_VERSION
            ERROR_VARIABLE CMINUS_XCRUN_VER_ERR
            OUTPUT_STRIP_TRAILING_WHITESPACE
            ERROR_STRIP_TRAILING_WHITESPACE
            RESULT_VARIABLE CMINUS_XCRUN_VER_RC)
    endif()
    if(NOT CMINUS_XCRUN OR NOT CMINUS_HOST_LD
       OR NOT CMINUS_XCRUN_SDK_RC EQUAL 0 OR NOT IS_DIRECTORY "${CMINUS_MACOS_SDK}"
       OR NOT CMINUS_XCRUN_VER_RC EQUAL 0 OR CMINUS_MACOS_SDK_VERSION STREQUAL "")
        message(FATAL_ERROR
            "macOS 链接依赖不完整，无法继续构建。\n"
            "  原因: 生成可执行文件需要系统链接器 ld，以及 xcrun 提供的 macOS SDK 路径和版本。\n"
            "  处理: 运行 xcode-select --install 安装 Xcode 命令行工具，然后确认下面两条都有输出：\n"
            "         xcrun --sdk macosx --show-sdk-path\n"
            "         xcrun --find ld\n"
            "         安装完成后重新运行 cmake。")
    endif()
    message(STATUS "macOS 链接依赖: ld=${CMINUS_HOST_LD}")
    message(STATUS "macOS SDK ${CMINUS_MACOS_SDK_VERSION}: ${CMINUS_MACOS_SDK}")
elseif(UNIX)
    cminus_require_program(CMINUS_HOST_CC cc)
    cminus_require_program(CMINUS_HOST_LD ld)
    if(NOT CMINUS_HOST_CC OR NOT CMINUS_HOST_LD)
        message(FATAL_ERROR
            "找不到系统链接器，无法继续构建。\n"
            "  原因: Linux 上生成可执行文件时由系统 cc 调用 ld，并链接 libstdc++、pthread 和 libm。\n"
            "  处理: Debian/Ubuntu 执行 sudo apt install build-essential；"
            "Fedora 执行 sudo dnf install gcc gcc-c++ binutils；"
            "Arch 执行 sudo pacman -S base-devel。\n"
            "         确认 `command -v cc` 和 `command -v ld` 都有输出后，重新运行 cmake。")
    endif()
    message(STATUS "Linux 链接依赖: cc=${CMINUS_HOST_CC}, ld=${CMINUS_HOST_LD}")
endif()

set(CMAKE_CXX_STANDARD 14)

aux_source_directory(src/lexer LEXER_SRCS)
aux_source_directory(src/parse PARSE_SRCS)
aux_source_directory(src/exception EXCEPTION_SRCS)
aux_source_directory(src/backend BACKEND_SRCS)
aux_source_directory(src/backend/ir BACKEND_IR_SRCS)
aux_source_directory(src/backend/x64 BACKEND_X64_SRCS)
aux_source_directory(src/backend/arm64 BACKEND_ARM64_SRCS)
aux_source_directory(src/backend/obj BACKEND_OBJ_SRCS)
aux_source_directory(src/build BUILD_SRCS)


# 主项目可执行目标（c--）
add_executable(
    ${CMAKE_PROJECT_NAME}
    src/main.cpp

    ${LEXER_SRCS}
    ${PARSE_SRCS}
    ${EXCEPTION_SRCS}
    ${BACKEND_SRCS}
    ${BACKEND_IR_SRCS}
    ${BACKEND_X64_SRCS}
    ${BACKEND_ARM64_SRCS}
    ${BACKEND_OBJ_SRCS}
    ${BUILD_SRCS}
)


# 标准库源码目录：开发构建里没有发行目录时，编译器回退到源码树里的 std/。
target_compile_definitions(${CMAKE_PROJECT_NAME} PRIVATE CMINUS_STD_DIR="${CMAKE_CURRENT_SOURCE_DIR}/std")

# 运行时 C ABI 静态库 libcminus_rt.a:生成的目标文件与它链接。
include("${CMAKE_CURRENT_SOURCE_DIR}/src/runtime/cabi/cabi.cmake")
cminus_add_rt_library("${CMAKE_CURRENT_SOURCE_DIR}")

find_package(Threads REQUIRED)
add_library(cminus_runtime INTERFACE)
target_include_directories(cminus_runtime INTERFACE "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_link_libraries(cminus_runtime INTERFACE Threads::Threads)
target_link_libraries(${CMAKE_PROJECT_NAME} PRIVATE cminus_runtime)

# Darwin 的原生栈检查假设使用 pthread 栈。可移动的语言栈
# 改为使用显式帧检查和受保护的保护页。
if(APPLE AND CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    target_compile_options(cminus_runtime INTERFACE -fno-stack-check)
endif()
if(WIN32 AND CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
    target_compile_options(cminus_runtime INTERFACE -fno-stack-check -fno-stack-protector)
endif()

# ---------------------------------------------------------------------------
# 发行安装布局：编译器、运行时库和标准库。链接器不随发行包提供，编译时使用系统自带的
# cc（Linux）或 ld（macOS）；缺失时编译器会报告具体原因与安装方法。
#   <prefix>/c--(.exe)        编译器
#   <prefix>/libcminus_rt.a   语言运行时
#   <prefix>/std/             标准库源码
# ---------------------------------------------------------------------------
install(TARGETS ${CMAKE_PROJECT_NAME} RUNTIME DESTINATION .)
install(TARGETS cminus_rt ARCHIVE DESTINATION .)
install(DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/std/" DESTINATION std)
