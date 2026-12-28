cmake_minimum_required(VERSION 3.29)
# 正式发布构建。测试请用独立目录:
#   cmake -B build-test -S test && cmake --build build-test && ctest --test-dir build-test
project(c--)

# ---------------------------------------------------------------------------
# 构建类型。裸 `cmake -B build` 默认没有优化、assert 生效，
# 和文档里的 Release 流程不一致；这里给出明确默认值。
# ---------------------------------------------------------------------------
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    message(STATUS "未指定 CMAKE_BUILD_TYPE，使用 RelWithDebInfo（优化 + 调试信息）")
    set(CMAKE_BUILD_TYPE RelWithDebInfo CACHE STRING "构建类型" FORCE)
endif()

# ---------------------------------------------------------------------------
# 系统链接依赖检查。编译出的 c-- 生成可执行文件时调用系统链接器：
#   macOS: xcrun（SDK 路径与版本）及 ld
#   Linux: cc 及 ld（cc 再调用 ld，并静态链接 libstdc++，同时链接 pthread 和 libm）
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
            "  原因: Linux 上生成可执行文件时由系统 cc 调用 ld，并静态链接 libstdc++，同时链接 pthread 和 libm。\n"
            "  处理: Debian/Ubuntu 执行 sudo apt install build-essential；"
            "Fedora 执行 sudo dnf install gcc gcc-c++ binutils；"
            "Arch 执行 sudo pacman -S base-devel。\n"
            "         确认 `command -v cc` 和 `command -v ld` 都有输出后，重新运行 cmake。")
    endif()
    message(STATUS "Linux 链接依赖: cc=${CMINUS_HOST_CC}, ld=${CMINUS_HOST_LD}")
endif()

# Windows MinGW needs C++17 (filesystem + if-init); other hosts stay on C++14.
if(WIN32)
    set(CMAKE_CXX_STANDARD 17)
else()
    set(CMAKE_CXX_STANDARD 14)
endif()

aux_source_directory(src/lexer LEXER_SRCS)
aux_source_directory(src/parse PARSE_SRCS)
aux_source_directory(src/exception EXCEPTION_SRCS)
aux_source_directory(src/backend/Target TARGET_SRCS)
aux_source_directory(src/backend/CodeGen CODEGEN_SRCS)
aux_source_directory(src/backend/SelectionDAG SELECTIONDAG_SRCS)
aux_source_directory(src/backend/IRTranslator IRTRANSLATOR_SRCS)
aux_source_directory(src/backend/Passes PASSES_SRCS)
aux_source_directory(src/backend/X86 X86_SRCS)
aux_source_directory(src/backend/AArch64 ARM64_SRCS)
aux_source_directory(src/backend/MC MC_SRCS)
aux_source_directory(src/irgen IRGEN_SRCS)
aux_source_directory(src/build BUILD_SRCS)

# 新的 IR 层（src/ir）：自包含，产出的 .ll 由 LLVM 工具链校验。
# irgen 把 AST 降级成这一层；src/backend 按 LLVM 骨架继续实现后端管线。
add_subdirectory(src/ir)

# ---------------------------------------------------------------------------
# 质量门禁：
#   CMINUS_WARNINGS=ON   给编译器全部源文件打开 -Wall -Wextra
#   CMINUS_SANITIZE=...  address / thread / undefined（空表示关闭）
# sanitizer 只作用于编译器本身：libcminus_rt.a 会被链接进用户程序，
# 若一起插桩，链接生成产物时就会缺少 __asan_* 符号。
# ---------------------------------------------------------------------------
option(CMINUS_WARNINGS "为编译器源文件打开 -Wall -Wextra" ON)
set(CMINUS_SANITIZE "" CACHE STRING "编译器 sanitizer：address/thread/undefined，空表示关闭")
if(WIN32 AND CMINUS_SANITIZE MATCHES "thread")
    message(FATAL_ERROR
        "Windows/MSYS2 工具链没有可用的 TSan 运行时，不能设置 "
        "CMINUS_SANITIZE=thread。\n"
        "  MSYS2 Clang 对 Windows 目标不支持 -fsanitize=thread，"
        "MinGW GCC 也没有 libtsan。\n"
        "  编译器 ASan、运行时 ASan 等 address 构建仍可用；TSan 门禁只在 "
        "Linux/macOS 运行。")
endif()
# 生成程序的宿主运行时库可以单独用 ASan 构建。编译器本身不会因此被插桩；
# 但生成 C-- 代码仍由本编译器翻译，不经过 clang 插桩。这里只影响随编译器
# 发布的宿主 libcminus_rt.a 以及生成程序的链接参数，交叉目标运行时不变。
set(CMINUS_RUNTIME_SANITIZE "" CACHE STRING
    "宿主运行时库与生成程序链接的 sanitizer：address 等，空表示关闭")

if(CMINUS_SANITIZE)
    set(CMINUS_SANITIZE_FLAGS -fsanitize=${CMINUS_SANITIZE} -fno-omit-frame-pointer)
    # cminus_ir 是独立静态库，不能只靠主目标的编译选项；否则向量/IR 代码不受检测，
    # 还会让未插桩的修改被插桩代码误报为 container-overflow。
    target_compile_options(cminus_ir PRIVATE ${CMINUS_SANITIZE_FLAGS})
endif()

if(CMINUS_WARNINGS AND CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
    set_source_files_properties(
        ${LEXER_SRCS} ${PARSE_SRCS} ${EXCEPTION_SRCS}
        ${TARGET_SRCS} ${CODEGEN_SRCS} ${SELECTIONDAG_SRCS} ${IRTRANSLATOR_SRCS}
        ${PASSES_SRCS} ${X86_SRCS} ${ARM64_SRCS} ${MC_SRCS} ${IRGEN_SRCS} ${BUILD_SRCS}
        src/backend/Driver.cpp
        PROPERTIES COMPILE_OPTIONS "-Wall;-Wextra")
endif()


# 主项目可执行目标（c--）
add_executable(
    ${CMAKE_PROJECT_NAME}
    src/main.cpp

    ${LEXER_SRCS}
    ${PARSE_SRCS}
    ${EXCEPTION_SRCS}
    src/backend/Driver.cpp
    ${TARGET_SRCS}
    ${CODEGEN_SRCS}
    ${SELECTIONDAG_SRCS}
    ${IRTRANSLATOR_SRCS}
    ${PASSES_SRCS}
    ${X86_SRCS} ${ARM64_SRCS}
    ${MC_SRCS}
    ${IRGEN_SRCS}
    ${BUILD_SRCS}
)


# 标准库源码目录：开发构建里没有发行目录时，编译器回退到源码树里的 std/。
target_compile_definitions(${CMAKE_PROJECT_NAME} PRIVATE
    CMINUS_STD_DIR="${CMAKE_CURRENT_SOURCE_DIR}/std"
    CMINUS_ANDROID_RUNNER="${CMAKE_CURRENT_SOURCE_DIR}/scripts/android/RunnerActivity.java")

# sanitizer 只插桩编译器本身（见上方 CMINUS_SANITIZE 说明）。
if(CMINUS_SANITIZE)
    target_compile_options(${CMAKE_PROJECT_NAME} PRIVATE ${CMINUS_SANITIZE_FLAGS})
    target_link_options(${CMAKE_PROJECT_NAME} PRIVATE -fsanitize=${CMINUS_SANITIZE})
endif()

if(CMINUS_RUNTIME_SANITIZE)
    if(WIN32 AND CMINUS_RUNTIME_SANITIZE MATCHES "thread")
        message(FATAL_ERROR
            "Windows/MSYS2 工具链没有可用的 TSan 运行时，不能设置 "
            "CMINUS_RUNTIME_SANITIZE=thread。\n"
            "  MSYS2 Clang 对 Windows 目标不支持 -fsanitize=thread，"
            "MinGW GCC 也没有 libtsan。\n"
            "  Windows 仍可使用 address：编译器 ASan 与运行时 C++ 核心 ASan "
            "由 test/run_runtime_asan_cases.sh 覆盖；\n"
            "  TSan 门禁只在 Linux/macOS 运行。")
    endif()
    # 编译器据此在生成宿主程序的链接命令行里补上同一组 -fsanitize 参数。
    target_compile_definitions(${CMAKE_PROJECT_NAME} PRIVATE
        CMINUS_RUNTIME_SANITIZE="${CMINUS_RUNTIME_SANITIZE}")
    message(STATUS "宿主运行时与生成程序 sanitizer: ${CMINUS_RUNTIME_SANITIZE}"
                   "（生成的 C-- 源码仍不经过 clang 插桩）")
endif()

# 运行时 C ABI 静态库 libcminus_rt.a:生成的目标文件与它链接。
include("${CMAKE_CURRENT_SOURCE_DIR}/src/runtime/cabi/cabi.cmake")
cminus_add_rt_library("${CMAKE_CURRENT_SOURCE_DIR}")

find_package(Threads REQUIRED)
add_library(cminus_runtime INTERFACE)
target_include_directories(cminus_runtime INTERFACE "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_link_libraries(cminus_runtime INTERFACE Threads::Threads)
target_link_libraries(${CMAKE_PROJECT_NAME} PRIVATE cminus_runtime)
target_link_libraries(${CMAKE_PROJECT_NAME} PRIVATE cminus_ir)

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
include("${CMAKE_CURRENT_SOURCE_DIR}/src/runtime/cabi/mobile.cmake")

install(CODE "
  if(EXISTS \"${CMAKE_BINARY_DIR}/rt\")
    file(COPY \"${CMAKE_BINARY_DIR}/rt/\" DESTINATION \"\${CMAKE_INSTALL_PREFIX}/rt\")
  endif()
")
install(TARGETS ${CMAKE_PROJECT_NAME} RUNTIME DESTINATION .)
install(TARGETS cminus_rt ARCHIVE DESTINATION .)
install(DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/std/" DESTINATION std)
install(FILES "${CMAKE_CURRENT_SOURCE_DIR}/scripts/android/RunnerActivity.java" DESTINATION android)

# ---------------------------------------------------------------------------
# 发行打包（CPack）。
#   cmake --install build --prefix dist/cminus-...
#   cpack --config build/CPackConfig.cmake
# 压缩包的版本与文件名：CMINUS_VERSION 可显式指定，否则取 git describe。
# 需要逐字节可复现的归档与校验清单时，使用 scripts/make-release.py。
# ---------------------------------------------------------------------------
if(NOT CMINUS_VERSION)
    if(DEFINED ENV{CMINUS_VERSION} AND NOT "$ENV{CMINUS_VERSION}" STREQUAL "")
        set(CMINUS_VERSION "$ENV{CMINUS_VERSION}")
    else()
        execute_process(
            COMMAND git describe --tags --always --dirty
            WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
            OUTPUT_VARIABLE CMINUS_GIT_VERSION
            OUTPUT_STRIP_TRAILING_WHITESPACE
            ERROR_QUIET
            RESULT_VARIABLE CMINUS_GIT_VERSION_RC)
        if(CMINUS_GIT_VERSION_RC EQUAL 0 AND CMINUS_GIT_VERSION)
            set(CMINUS_VERSION "${CMINUS_GIT_VERSION}")
        else()
            set(CMINUS_VERSION "0.0.0")
        endif()
    endif()
    string(REGEX REPLACE "^v" "" CMINUS_VERSION "${CMINUS_VERSION}")
    set(CMINUS_VERSION "${CMINUS_VERSION}" CACHE STRING "发行包版本号" FORCE)
endif()

if(APPLE)
    set(CMINUS_OS_NAME macos)
elseif(WIN32)
    set(CMINUS_OS_NAME windows)
else()
    set(CMINUS_OS_NAME linux)
endif()
if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64|amd64)$")
    set(CMINUS_CPU_NAME x64)
elseif(CMAKE_SYSTEM_PROCESSOR MATCHES "^(aarch64|arm64|ARM64)$")
    set(CMINUS_CPU_NAME arm64)
else()
    set(CMINUS_CPU_NAME "${CMAKE_SYSTEM_PROCESSOR}")
endif()

set(CPACK_PACKAGE_NAME "cminus")
set(CPACK_PACKAGE_VENDOR "c--")
set(CPACK_PACKAGE_DESCRIPTION_SUMMARY "c-- compiler, runtime and standard library")
set(CPACK_PACKAGE_VERSION "${CMINUS_VERSION}")
set(CPACK_PACKAGE_FILE_NAME "cminus-${CMINUS_VERSION}-${CMINUS_OS_NAME}-${CMINUS_CPU_NAME}")
set(CPACK_INCLUDE_TOPLEVEL_DIRECTORY ON)
if(WIN32)
    set(CMINUS_CPACK_GENERATOR "ZIP" CACHE STRING "CPack 发行包格式（默认 Windows 为 ZIP，其余为 TGZ）")
else()
    set(CMINUS_CPACK_GENERATOR "TGZ" CACHE STRING "CPack 发行包格式（默认 Windows 为 ZIP，其余为 TGZ）")
endif()
set(CPACK_GENERATOR "${CMINUS_CPACK_GENERATOR}")
include(CPack)
