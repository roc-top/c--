cmake_minimum_required(VERSION 3.29)
if(NOT CMINUS_RUN_ONE AND NOT CMINUS_RUN_E2E AND NOT CMINUS_RUN_BUILD AND NOT CMINUS_RUN_DIRECT AND NOT CMINUS_RUN_SYSLINK)
    project(cminus_tests LANGUAGES CXX)
endif()

# test/CMakeLists.txt：测试构建入口，与正式构建分开
# 测试构建入口，与正式发布的 CMakeLists.txt 分开。
#
# 配置并运行（在仓库根目录）:
#   cmake -B build-test -S test
#   cmake --build build-test -j
#   ctest --test-dir build-test --output-on-failure
#
# 或生成脚本后直接跑:
#   cmake --build build-test --target check
#
# 单测包装（由 ctest 调用，不要手动跑）:
#   cmake -DCMINUS_RUN_ONE=1 -DCMINUS_COMPILER=... -DCMINUS_SOURCE=... -P test/CMakeLists.txt

# 内部目标名 "linux-x64" 拆成命令行写法 --platform=linux --arch=x86_64，结果为列表。
macro(cminus_target_flags out target)
    string(REGEX MATCH "^([a-z]+)-([a-z0-9]+)$" _cminus_tmatch "${target}")
    set(_cminus_tos "${CMAKE_MATCH_1}")
    set(_cminus_tcpu "${CMAKE_MATCH_2}")
    if(_cminus_tcpu STREQUAL "x64")
        set(_cminus_tcpu "x86_64")
    endif()
    set(${out} "--platform=${_cminus_tos}" "--arch=${_cminus_tcpu}")
endmacro()

# ---------------------------------------------------------------------------
# c-- build 运行器：复制项目夹具到工作目录，构建 app，运行产物，再次构建须命中对象缓存。
#   CMINUS_PROJECT 为夹具目录；CMINUS_WORKDIR 为工作副本位置
# ---------------------------------------------------------------------------
if(CMINUS_RUN_BUILD)
    if(NOT CMINUS_COMPILER OR NOT CMINUS_PROJECT OR NOT CMINUS_WORKDIR)
        message(FATAL_ERROR "CMINUS_RUN_BUILD 需要 CMINUS_COMPILER、CMINUS_PROJECT、CMINUS_WORKDIR")
    endif()
    file(REMOVE_RECURSE "${CMINUS_WORKDIR}")
    file(COPY "${CMINUS_PROJECT}/" DESTINATION "${CMINUS_WORKDIR}")

    execute_process(COMMAND "${CMINUS_COMPILER}" build
        WORKING_DIRECTORY "${CMINUS_WORKDIR}"
        RESULT_VARIABLE _rv OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
    if(NOT _rv EQUAL 0)
        message(FATAL_ERROR "c-- build 失败 exit=${_rv}\n${_out}${_err}")
    endif()
    if(NOT EXISTS "${CMINUS_WORKDIR}/cminus.lock")
        message(FATAL_ERROR "缺少 cminus.lock")
    endif()
    if(NOT EXISTS "${CMINUS_WORKDIR}/.cminus/packages/mathx")
        message(FATAL_ERROR "缺少依赖包快照 .cminus/packages/mathx")
    endif()

    execute_process(COMMAND "${CMINUS_WORKDIR}/build/bin/app"
        WORKING_DIRECTORY "${CMINUS_WORKDIR}"
        RESULT_VARIABLE _rv OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
    if(NOT _rv EQUAL 0 OR NOT "${_out}" STREQUAL "v 42\n")
        message(FATAL_ERROR "产物输出不一致 exit=${_rv}\n--- 实际 ---\n${_out}${_err}\n--- 期望 ---\nv 42")
    endif()

    # 第二次构建：源码未变化，应命中对象缓存。
    execute_process(COMMAND "${CMINUS_COMPILER}" build app
        WORKING_DIRECTORY "${CMINUS_WORKDIR}"
        RESULT_VARIABLE _rv OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
    if(NOT _rv EQUAL 0)
        message(FATAL_ERROR "第二次 c-- build 失败 exit=${_rv}\n${_out}${_err}")
    endif()
    file(READ "${CMINUS_WORKDIR}/.cminus/native/build.json" _json)
    if(NOT _json MATCHES "\"hit\": true")
        message(FATAL_ERROR "第二次构建没有命中对象缓存:\n${_json}")
    endif()

    # --check 目标只做前端检查，不写产物。
    execute_process(COMMAND "${CMINUS_COMPILER}" build tool
        WORKING_DIRECTORY "${CMINUS_WORKDIR}"
        RESULT_VARIABLE _rv OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
    if(NOT _rv EQUAL 0 OR EXISTS "${CMINUS_WORKDIR}/build/bin/tool")
        message(FATAL_ERROR "check 目标行为不正确 exit=${_rv}\n${_out}${_err}")
    endif()
    return()
endif()

# ---------------------------------------------------------------------------
# 直接编译不产生项目缓存：复制项目夹具，直接编译入口文件，项目中不得出现 .cminus、cminus.lock 或 build。
# ---------------------------------------------------------------------------
if(CMINUS_RUN_DIRECT)
    if(NOT CMINUS_COMPILER OR NOT CMINUS_PROJECT OR NOT CMINUS_WORKDIR)
        message(FATAL_ERROR "CMINUS_RUN_DIRECT 需要 CMINUS_COMPILER、CMINUS_PROJECT、CMINUS_WORKDIR")
    endif()
    file(REMOVE_RECURSE "${CMINUS_WORKDIR}")
    file(COPY "${CMINUS_PROJECT}/" DESTINATION "${CMINUS_WORKDIR}")
    execute_process(COMMAND "${CMINUS_COMPILER}" app/main.c-- -o "${CMINUS_WORKDIR}/direct_app"
        WORKING_DIRECTORY "${CMINUS_WORKDIR}"
        RESULT_VARIABLE _rv OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
    if(NOT _rv EQUAL 0)
        message(FATAL_ERROR "直接编译失败 exit=${_rv}\n${_out}${_err}")
    endif()
    foreach(_forbidden .cminus cminus.lock build)
        if(EXISTS "${CMINUS_WORKDIR}/${_forbidden}")
            message(FATAL_ERROR "直接编译不应生成 ${_forbidden}")
        endif()
    endforeach()
    execute_process(COMMAND "${CMINUS_WORKDIR}/direct_app"
        WORKING_DIRECTORY "${CMINUS_WORKDIR}"
        RESULT_VARIABLE _rv OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
    if(NOT _rv EQUAL 0 OR NOT "${_out}" STREQUAL "v 42\n")
        message(FATAL_ERROR "直接编译产物输出不一致 exit=${_rv}\n${_out}${_err}")
    endif()
    return()
endif()

# ---------------------------------------------------------------------------
# 系统链接器：链接只调用系统自带的 cc（Linux）或 ld（macOS）。这里用 PATH 中的假 cc 记录参数；
# 再把 PATH 清空，检查缺少系统工具时的报错内容。
# ---------------------------------------------------------------------------
if(CMINUS_RUN_SYSLINK)
    if(NOT CMINUS_COMPILER OR NOT CMINUS_RUNTIME_LIB OR NOT CMINUS_STD_SRC OR NOT CMINUS_SOURCE OR NOT CMINUS_WORKDIR)
        message(FATAL_ERROR "CMINUS_RUN_SYSLINK 参数不完整")
    endif()
    # 宿主决定系统链接器：Linux 用 cc 链接 linux-x64；macOS 用 ld 链接 macos-x64。
    if(CMAKE_HOST_SYSTEM_NAME STREQUAL "Darwin")
        set(_tool ld)
        set(_target macos-x64)
        set(_libflag -lc++)
    else()
        set(_tool cc)
        set(_target linux-x64)
        set(_libflag -lstdc++)
    endif()
    set(_dist "${CMINUS_WORKDIR}/dist")
    set(_fake "${CMINUS_WORKDIR}/fakebin")
    set(_empty "${CMINUS_WORKDIR}/emptybin")
    set(_orig_path "$ENV{PATH}")
    file(REMOVE_RECURSE "${CMINUS_WORKDIR}")
    file(MAKE_DIRECTORY "${_dist}" "${_fake}" "${_empty}" "${CMINUS_WORKDIR}/src")
    file(COPY_FILE "${CMINUS_COMPILER}" "${_dist}/c--")
    file(COPY_FILE "${CMINUS_RUNTIME_LIB}" "${_dist}/libcminus_rt.a")
    file(COPY "${CMINUS_STD_SRC}/" DESTINATION "${_dist}/std")
    file(COPY_FILE "${CMINUS_SOURCE}" "${CMINUS_WORKDIR}/src/prog.c--")
    file(WRITE "${_fake}/${_tool}" "#!/bin/sh
d=$(dirname \"$0\")
printf '%s\\n' \"$@\" > \"$d/${_tool}.args\"
prev=\"\"
for a in \"$@\"; do
  if [ \"$prev\" = \"-o\" ]; then : > \"$a\"; fi
  prev=\"$a\"
done
")
    file(CHMOD "${_fake}/${_tool}" PERMISSIONS OWNER_READ OWNER_WRITE OWNER_EXECUTE GROUP_READ GROUP_EXECUTE WORLD_READ WORLD_EXECUTE)

    # 1. 系统链接器存在：按系统链接器的参数调用。
    set(ENV{PATH} "${_fake}:${_orig_path}")
    cminus_target_flags(_tflags ${_target})
    execute_process(COMMAND "${_dist}/c--" ${_tflags} "${CMINUS_WORKDIR}/src/prog.c--" -o "${CMINUS_WORKDIR}/prog"
        WORKING_DIRECTORY "${CMINUS_WORKDIR}"
        RESULT_VARIABLE _rv OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
    if(NOT _rv EQUAL 0)
        message(FATAL_ERROR "系统链接失败 exit=${_rv}\n${_out}${_err}")
    endif()
    file(READ "${_fake}/${_tool}.args" _args)
    foreach(_want "${CMINUS_WORKDIR}/prog.o" "-o" "${CMINUS_WORKDIR}/prog.tmp" "${_dist}/libcminus_rt.a" "${_libflag}")
        string(FIND "${_args}" "${_want}" _pos)
        if(_pos EQUAL -1)
            message(FATAL_ERROR "链接参数缺少 ${_want}:\n${_args}")
        endif()
    endforeach()
    if(NOT EXISTS "${CMINUS_WORKDIR}/prog")
        message(FATAL_ERROR "链接器未生成最终输出")
    endif()

    # 2. PATH 中没有系统链接器：失败，并说明原因、搜索路径和处理方法。
    set(ENV{PATH} "${_empty}")
    execute_process(COMMAND "${_dist}/c--" ${_tflags} "${CMINUS_WORKDIR}/src/prog.c--" -o "${CMINUS_WORKDIR}/prog2"
        WORKING_DIRECTORY "${CMINUS_WORKDIR}"
        RESULT_VARIABLE _rv OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
    set(ENV{PATH} "${_orig_path}")
    if(_rv EQUAL 0)
        message(FATAL_ERROR "缺少系统链接器时不应成功")
    endif()
    if(CMAKE_HOST_SYSTEM_NAME STREQUAL "Darwin")
        # macOS 上 xcrun 也找不到，先报告 SDK；两种报错都要包含原因。
        set(_wants "原因:" "处理:")
    else()
        set(_wants "找不到系统链接器 cc" "原因:" "搜索的 PATH:" "处理:")
    endif()
    foreach(_want ${_wants})
        string(FIND "${_err}" "${_want}" _pos)
        if(_pos EQUAL -1)
            message(FATAL_ERROR "缺少系统链接器时的诊断缺少 ${_want}:\n${_err}")
        endif()
    endforeach()

    # 3. 宿主与目标平台不一致：不尝试调用系统链接器，直接说明原因。
    if(CMAKE_HOST_SYSTEM_NAME STREQUAL "Darwin")
        set(_cross linux-x64)
    else()
        set(_cross macos-x64)
    endif()
    cminus_target_flags(_cross_flags ${_cross})
    execute_process(COMMAND "${_dist}/c--" ${_cross_flags} "${CMINUS_WORKDIR}/src/prog.c--" -o "${CMINUS_WORKDIR}/prog3"
        WORKING_DIRECTORY "${CMINUS_WORKDIR}"
        RESULT_VARIABLE _rv OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
    if(_rv EQUAL 0)
        message(FATAL_ERROR "跨平台链接不应成功")
    endif()
    string(FIND "${_err}" "不能在当前主机上链接该目标" _pos)
    if(_pos EQUAL -1)
        message(FATAL_ERROR "跨平台链接的诊断不正确:\n${_err}")
    endif()
    return()
endif()

# ---------------------------------------------------------------------------
# 端到端运行器：编译 .c-- 、运行产物，对照 .expect
#   .expect 第一行是退出码，其余是标准输出
# ---------------------------------------------------------------------------
if(CMINUS_RUN_E2E)
    if(NOT CMINUS_COMPILER OR NOT CMINUS_SOURCE OR NOT CMINUS_WORKDIR)
        message(FATAL_ERROR "CMINUS_RUN_E2E 需要 CMINUS_COMPILER、CMINUS_SOURCE、CMINUS_WORKDIR")
    endif()
    get_filename_component(_name "${CMINUS_SOURCE}" NAME_WE)
    get_filename_component(_dir "${CMINUS_SOURCE}" DIRECTORY)
    set(_exe "${CMINUS_WORKDIR}/${_name}")
    file(MAKE_DIRECTORY "${CMINUS_WORKDIR}")
    set(_e2e_extra)
    if(CMINUS_EXTRA_ARGS)
        separate_arguments(_e2e_extra UNIX_COMMAND "${CMINUS_EXTRA_ARGS}")
    endif()
    execute_process(
        COMMAND "${CMINUS_COMPILER}" "${CMINUS_SOURCE}" ${_e2e_extra} -o "${_exe}"
        RESULT_VARIABLE _crv OUTPUT_VARIABLE _cout ERROR_VARIABLE _cerr
    )
    if(NOT _crv EQUAL 0)
        message(FATAL_ERROR "编译失败 exit=${_crv}\n${_cout}${_cerr}")
    endif()
    # 可选的伴随文件：<name>.stdin 作为标准输入；<name>.data 复制进工作目录供程序打开。
    set(_input_args "")
    if(EXISTS "${_dir}/${_name}.stdin")
        set(_input_args INPUT_FILE "${_dir}/${_name}.stdin")
    endif()
    if(EXISTS "${_dir}/${_name}.data")
        file(COPY_FILE "${_dir}/${_name}.data" "${CMINUS_WORKDIR}/${_name}.data" ONLY_IF_DIFFERENT)
    endif()
    execute_process(
        COMMAND "${_exe}"
        WORKING_DIRECTORY "${CMINUS_WORKDIR}"
        ${_input_args}
        RESULT_VARIABLE _rv OUTPUT_VARIABLE _out ERROR_VARIABLE _err
        ENCODING UTF-8
    )
    # 期望输出可按平台覆盖：<name>.expect.<系统名> 优先（如 errno 数值随系统不同）。
    # 脚本模式(-P)下 CMAKE_SYSTEM_NAME 未定义，因此使用 CMAKE_HOST_SYSTEM_NAME。
    set(_expect_file "${_dir}/${_name}.expect")
    if(EXISTS "${_dir}/${_name}.expect.${CMAKE_HOST_SYSTEM_NAME}")
        set(_expect_file "${_dir}/${_name}.expect.${CMAKE_HOST_SYSTEM_NAME}")
    endif()
    file(READ "${_expect_file}" _expect)
    # Windows 检出/管道可能带 CRLF；与运行时字节输出统一成 \n 再比较。
    string(REPLACE "\r\n" "\n" _expect "${_expect}")
    string(REPLACE "\r" "\n" _expect "${_expect}")
    string(REPLACE "\r\n" "\n" _out "${_out}")
    string(REPLACE "\r" "\n" _out "${_out}")
    string(REGEX MATCH "^[0-9]+" _expect_code "${_expect}")
    string(REGEX REPLACE "^[0-9]+\n?" "" _expect_out "${_expect}")
    if(NOT "${_rv}" STREQUAL "${_expect_code}")
        message(FATAL_ERROR "退出码 ${_rv}，期望 ${_expect_code}\nstdout:\n${_out}\nstderr:\n${_err}")
    endif()
    if(NOT "${_out}" STREQUAL "${_expect_out}")
        message(FATAL_ERROR "标准输出不一致\n--- 实际 ---\n${_out}\n--- 期望 ---\n${_expect_out}")
    endif()
    # 可选的诊断文件：<name>.diag 每行是一段必须出现在标准错误中的文本。
    if(EXISTS "${_dir}/${_name}.diag")
        file(STRINGS "${_dir}/${_name}.diag" _diag_lines)
        foreach(_line IN LISTS _diag_lines)
            if(NOT _line STREQUAL "")
                string(FIND "${_err}" "${_line}" _pos)
                if(_pos EQUAL -1)
                    message(FATAL_ERROR "标准错误缺少诊断文本: ${_line}\n--- stderr ---\n${_err}")
                endif()
            endif()
        endforeach()
    endif()
    return()
endif()

# ---------------------------------------------------------------------------
# 单文件运行器：把崩溃/非零退出统一成可被 ctest 判断的结果
# ---------------------------------------------------------------------------
if(CMINUS_RUN_ONE)
    if(NOT CMINUS_COMPILER OR NOT CMINUS_SOURCE)
        message(FATAL_ERROR "CMINUS_RUN_ONE 需要 CMINUS_COMPILER 和 CMINUS_SOURCE")
    endif()
    set(_cmd "${CMINUS_COMPILER}")
    list(APPEND _cmd "${CMINUS_SOURCE}")
    if(CMINUS_EXTRA_ARGS)
        separate_arguments(_extra UNIX_COMMAND "${CMINUS_EXTRA_ARGS}")
        list(APPEND _cmd ${_extra})
    endif()
    # 只生成产物的用例把可执行文件写到构建目录，不落在源码树 test/ 下。
    # 已指定 -o 或 --check 的用例保持原样。
    if(NOT CMINUS_EXTRA_ARGS MATCHES "(^| )(-o|--check)( |$)")
        if(NOT CMINUS_OUTPUT_DIR)
            set(CMINUS_OUTPUT_DIR "${CMAKE_CURRENT_LIST_DIR}/../build/test-artifacts")
        endif()
        file(MAKE_DIRECTORY "${CMINUS_OUTPUT_DIR}")
        get_filename_component(_out_name "${CMINUS_SOURCE}" NAME_WE)
        list(APPEND _cmd -o "${CMINUS_OUTPUT_DIR}/${_out_name}")
    endif()
    execute_process(
        COMMAND ${_cmd}
        RESULT_VARIABLE _rv
        OUTPUT_VARIABLE _out
        ERROR_VARIABLE _err
    )
    set(_combined "${_out}${_err}")
    if(_combined)
        message(STATUS "${_combined}")
    endif()
    if(CMINUS_EXPECT_FAIL)
        if(_rv EQUAL 0)
            message(FATAL_ERROR "${CMINUS_SOURCE} 应当失败，实际成功")
        endif()
    else()
        if(NOT _rv EQUAL 0)
            message(FATAL_ERROR "${CMINUS_SOURCE} 应当成功，实际 exit=${_rv}")
        endif()
    endif()
    return()
endif()

set(CMAKE_CXX_STANDARD 14)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

get_filename_component(CMINUS_ROOT "${CMAKE_CURRENT_LIST_DIR}/.." ABSOLUTE)

# 与根 CMakeLists.txt 中的系统链接依赖检查保持一致（测试工程独立配置，不能 include 根工程）：
# 缺少系统链接器或 xcrun 时停止配置并给出安装方法。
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

aux_source_directory("${CMINUS_ROOT}/src/lexer" LEXER_SRCS)
aux_source_directory("${CMINUS_ROOT}/src/parse" PARSE_SRCS)
aux_source_directory("${CMINUS_ROOT}/src/exception" EXCEPTION_SRCS)
aux_source_directory("${CMINUS_ROOT}/src/backend" BACKEND_SRCS)
aux_source_directory("${CMINUS_ROOT}/src/backend/ir" BACKEND_IR_SRCS)
aux_source_directory("${CMINUS_ROOT}/src/backend/x64" BACKEND_X64_SRCS)
aux_source_directory("${CMINUS_ROOT}/src/backend/arm64" BACKEND_ARM64_SRCS)
aux_source_directory("${CMINUS_ROOT}/src/backend/obj" BACKEND_OBJ_SRCS)
aux_source_directory("${CMINUS_ROOT}/src/build" BUILD_SRCS)

add_executable(
    c--
    "${CMINUS_ROOT}/src/main.cpp"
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

target_compile_definitions(c-- PRIVATE CMINUS_STD_DIR="${CMINUS_ROOT}/std")

enable_testing()

# AArch64 编码器与 clang 汇编器逐字对照(期望值见 arm64_asm_ref.s)。
add_executable(arm64_asm_test "${CMINUS_ROOT}/test/arm64_asm_test.cpp" "${CMINUS_ROOT}/src/backend/arm64/Asm.cpp")
add_test(NAME arm64_asm COMMAND arm64_asm_test)
set_tests_properties(arm64_asm PROPERTIES LABELS "objfmt")

# 项目构建子系统：SHA-256 标准向量与严格 JSON 规则。
add_executable(build_unit_test "${CMINUS_ROOT}/test/build_unit_test.cpp"
    "${CMINUS_ROOT}/src/build/Json.cpp" "${CMINUS_ROOT}/src/build/Sha256.cpp")
target_compile_features(build_unit_test PRIVATE cxx_std_14)
add_test(NAME build_unit COMMAND build_unit_test)
set_tests_properties(build_unit PROPERTIES LABELS "build")

function(cminus_add_source_test test_file)
    get_filename_component(_name "${test_file}" NAME_WE)
    set(_expect_fail 0)
    if(_name MATCHES "_err_")
        set(_expect_fail 1)
    endif()

    set(_args
        -DCMINUS_RUN_ONE=1
        -DCMINUS_COMPILER=$<TARGET_FILE:c-->
        -DCMINUS_SOURCE=${test_file}
        -DCMINUS_OUTPUT_DIR=${CMAKE_CURRENT_BINARY_DIR}/cminus-artifacts
        -DCMINUS_EXPECT_FAIL=${_expect_fail}
        -P "${CMINUS_ROOT}/test/CMakeLists.txt"
    )
    # 这些用例只检查能否通过前端。
    list(APPEND _args "-DCMINUS_EXTRA_ARGS=--check")

    add_test(NAME ${_name} COMMAND ${CMAKE_COMMAND} ${_args})
    set_tests_properties(${_name} PROPERTIES
        WORKING_DIRECTORY "${CMINUS_ROOT}"
        LABELS "cminus"
    )
endfunction()

file(GLOB CMINUS_TEST_SOURCES CONFIGURE_DEPENDS "${CMINUS_ROOT}/test/*.c--")
list(SORT CMINUS_TEST_SOURCES)
foreach(_src ${CMINUS_TEST_SOURCES})
    cminus_add_source_test("${_src}")
endforeach()

# 端到端：编译、链接并运行。依赖运行时静态库，产物放在构建目录。
function(cminus_add_e2e_test e2e_file)
    get_filename_component(_name "${e2e_file}" NAME_WE)
    foreach(_variant default single)
        set(_test e2e_${_name})
        if(_variant STREQUAL "single")
            set(_test e2e_${_name}_1proc)
        endif()
        add_test(NAME ${_test} COMMAND ${CMAKE_COMMAND}
            -DCMINUS_RUN_E2E=1
            -DCMINUS_COMPILER=$<TARGET_FILE:c-->
            -DCMINUS_SOURCE=${e2e_file}
            -DCMINUS_WORKDIR=${CMAKE_BINARY_DIR}/e2e/${_variant}
            -P "${CMINUS_ROOT}/test/CMakeLists.txt")
        set_tests_properties(${_test} PROPERTIES TIMEOUT 60 LABELS "e2e")
        if(_variant STREQUAL "single")
            set_tests_properties(${_test} PROPERTIES ENVIRONMENT "CMINUS_WORKERS=1;CMINUS_GC_GROWTH=0")
        endif()
    endforeach()
endfunction()
file(MAKE_DIRECTORY "${CMAKE_BINARY_DIR}/objfmt")
# 跨目标：只生成目标文件，验证各格式写入器和代码生成不报错（不能在这台机器上运行）。
foreach(_target linux-x64 windows-x64 macos-x64 linux-arm64 windows-arm64 macos-arm64)
    cminus_target_flags(_tflags ${_target})
    string(REPLACE ";" " " _tflags_str "${_tflags}")
    foreach(_prog gc_stack strings objects recursion float exceptions tasks io_file io_stdin io_tasks virtual_methods field_init static_members array_ops member_tasks constructor_method await_group canceller_timeout atomic_basic atomic_concurrent array_semantics array_atomic array_gc const_ctor_return import_modules import_alias string_slice float_div_zero paren_postfix scope_order text_utf8 ctor_base const_silent_write)
        set(_obj ${CMAKE_BINARY_DIR}/objfmt/${_prog}-${_target}.o)
        add_test(NAME objfmt_${_prog}_${_target} COMMAND ${CMAKE_COMMAND}
            -DCMINUS_RUN_ONE=1
            -DCMINUS_COMPILER=$<TARGET_FILE:c-->
            -DCMINUS_SOURCE=${CMINUS_ROOT}/test/e2e/${_prog}.c--
            "-DCMINUS_EXTRA_ARGS=${_tflags_str} --type=obj -o ${_obj}"
            -DCMINUS_EXPECT_FAIL=0
            -P "${CMINUS_ROOT}/test/CMakeLists.txt")
        set_tests_properties(objfmt_${_prog}_${_target} PROPERTIES TIMEOUT 30 LABELS "objfmt")
    endforeach()
endforeach()

# 命令行选项：已预留的选项必须报“尚未实现”；已删除的选项与其他未知选项统一报“无法识别”，不做兼容提示。
# 每项：名称|参数(多个用 ~ 分隔)|期望文本|目录
#   目录为 "-" 时，参数后追加源文件 e2e/exceptions.c--；否则在该目录（相对测试根）中运行。
set(_cli_cases
    "cli_bad_safepoints|--safepoints=none|仅支持 async、poll 或 always|-"
    "cli_reserved_deep_optimize|--deep-optimize|尚未实现|-"
    "cli_reserved_platform_android|--platform=android|尚未实现|-"
    "cli_reserved_arch_riscv64|--arch=riscv64|尚未实现|-"
    "cli_reserved_type_desktop|--type=desktop|尚未实现|-"
    "cli_reserved_type_web|--type=web|尚未实现|-"
    "cli_unknown_type_value|--type=exe|未知的构建类型|-"
    "cli_unknown_debug_info|-g|无法识别|-"
    "cli_unknown_emit_shared|--emit-shared|无法识别|-"
    "cli_unknown_target|--target=linux-x64|无法识别|-"
    "cli_unknown_debug|--debug|无法识别|-"
    "cli_unknown_emit_obj|--emit-obj|无法识别|-"
    "cli_unknown_emit_ir|--emit-ir|无法识别|-"
    "cli_unknown_tokens|--tokens|无法识别|-"
    "cli_check_rejects_obj|--check~--type=obj|不能同时使用|-"
    "cli_link_rejects_obj|--type=obj~--link=x.o|--link 只用于|-"
    "cli_build_link_rejects_obj|build|--link 与 --type=obj 不能同时使用|test/project_bad/link_obj"
    "cli_build_rejects_output|build~-o~x|不接受 -o|test/project_build"
    "cli_build_rejects_type|build~--type=obj|不接受 --type=obj|test/project_build"
    "cli_build_rejects_check|build~--check|不接受 --check|test/project_build"
    "cli_build_missing_config|build~--config=nope.json|找不到配置文件|test/project_build"
    "cfg_unknown_field|build|有未知字段: platform|test/project_bad/unknown_field"
    "cfg_check_field|build|有未知字段: check|test/project_bad/check_field"
    "cfg_args_positional|build|中有非选项的词|test/project_bad/args_positional"
    "cfg_args_reserved|build|尚未实现|test/project_bad/args_reserved"
    "cfg_args_output_value|build|中有非选项的词: other.c--|test/project_bad/args_output_value"
    "cfg_type_desktop|build|--type=desktop 尚未实现|test/project_bad/type_desktop")
foreach(_case IN LISTS _cli_cases)
    string(REPLACE "|" ";" _parts "${_case}")
    list(GET _parts 0 _name)
    list(GET _parts 1 _opt)
    list(GET _parts 2 _expect)
    list(GET _parts 3 _dir)
    if(WIN32 AND _opt MATCHES "^build($|~)")
        set(_expect "build 子命令尚未在 Windows 上实现")
    endif()
    set(_args
        -DCMINUS_COMPILER=$<TARGET_FILE:c-->
        -DCMINUS_CLI_OPT=${_opt}
        -DCMINUS_CLI_EXPECT=${_expect})
    if(_dir STREQUAL "-")
        list(APPEND _args -DCMINUS_CLI_SOURCE=${CMINUS_ROOT}/test/e2e/exceptions.c--)
    else()
        list(APPEND _args -DCMINUS_CLI_DIR=${CMINUS_ROOT}/${_dir})
    endif()
    add_test(NAME ${_name} COMMAND ${CMAKE_COMMAND} ${_args}
        -P "${CMINUS_ROOT}/test/cli_expect.cmake")
    set_tests_properties(${_name} PROPERTIES TIMEOUT 30 LABELS "cli")
endforeach()

# arm64 代码在 Unicorn 模拟器里真正执行(需要 python 的 unicorn 包；找不到就跳过)。
# 指定解释器: cmake -DCMINUS_UNICORN_PYTHON=/path/to/python
if(NOT CMINUS_UNICORN_PYTHON)
    find_package(Python3 QUIET COMPONENTS Interpreter)
    if(Python3_EXECUTABLE)
        set(CMINUS_UNICORN_PYTHON "${Python3_EXECUTABLE}")
    endif()
endif()
if(CMINUS_UNICORN_PYTHON)
    execute_process(COMMAND "${CMINUS_UNICORN_PYTHON}" -c "import unicorn"
                    RESULT_VARIABLE _uc_rc OUTPUT_QUIET ERROR_QUIET)
    if(_uc_rc EQUAL 0)
        foreach(_prog arith recursion float arrays strings objects exit_code exceptions gc_stack virtual_methods field_init static_members array_ops constructor_method atomic_basic array_semantics const_ctor_return import_modules import_alias string_slice float_div_zero paren_postfix scope_order ctor_base const_silent_write wchar_range ufcs_receiver_once exc_location)
            set(_obj ${CMAKE_BINARY_DIR}/objfmt/${_prog}-emu-arm64.o)
            add_test(NAME arm64emu_${_prog} COMMAND ${CMAKE_COMMAND}
                -DCMINUS_RUN_ONE=1
                -DCMINUS_COMPILER=$<TARGET_FILE:c-->
                -DCMINUS_SOURCE=${CMINUS_ROOT}/test/e2e/${_prog}.c--
                "-DCMINUS_EXTRA_ARGS=--platform=linux --arch=arm64 --type=obj -o ${_obj}"
                -DCMINUS_EXPECT_FAIL=0
                -P "${CMINUS_ROOT}/test/CMakeLists.txt")
            add_test(NAME arm64emu_run_${_prog}
                COMMAND "${CMINUS_UNICORN_PYTHON}" ${CMINUS_ROOT}/test/arm64_emu/run.py ${_obj}
                        ${CMINUS_ROOT}/test/e2e/${_prog}.expect)
            set_tests_properties(arm64emu_${_prog} PROPERTIES TIMEOUT 30 LABELS "arm64emu" FIXTURES_SETUP emu_${_prog})
            set_tests_properties(arm64emu_run_${_prog} PROPERTIES TIMEOUT 120 LABELS "arm64emu" FIXTURES_REQUIRED emu_${_prog})
        endforeach()
    else()
        message(STATUS "未找到 unicorn，跳过 arm64 模拟执行测试")
    endif()
endif()

file(GLOB CMINUS_E2E_SOURCES CONFIGURE_DEPENDS "${CMINUS_ROOT}/test/e2e/*.c--")
list(SORT CMINUS_E2E_SOURCES)
foreach(_src ${CMINUS_E2E_SOURCES})
    cminus_add_e2e_test("${_src}")
endforeach()
# 项目根是最近一层含 config.json 的祖先目录：入口在 app/ 下，仍能 import 项目根下的 lib.util。
cminus_add_e2e_test("${CMINUS_ROOT}/test/project_root/app/project_root.c--")

# Project build/dependency resolution and POSIX fake-linker tests require the
# POSIX build driver; Windows rejection is covered by the CLI tests above.
if(NOT WIN32)
# c-- build：依赖包快照、cminus.lock、对象缓存与 check 目标。
add_test(NAME build_project COMMAND ${CMAKE_COMMAND}
    -DCMINUS_RUN_BUILD=1
    -DCMINUS_COMPILER=$<TARGET_FILE:c-->
    -DCMINUS_PROJECT=${CMINUS_ROOT}/test/project_build
    -DCMINUS_WORKDIR=${CMAKE_BINARY_DIR}/build_project
    -P "${CMINUS_ROOT}/test/CMakeLists.txt")
set_tests_properties(build_project PROPERTIES TIMEOUT 120 LABELS "build")

# 直接编译不写项目缓存、快照或锁。
add_test(NAME build_direct_no_cache COMMAND ${CMAKE_COMMAND}
    -DCMINUS_RUN_DIRECT=1
    -DCMINUS_COMPILER=$<TARGET_FILE:c-->
    -DCMINUS_PROJECT=${CMINUS_ROOT}/test/project_build
    -DCMINUS_WORKDIR=${CMAKE_BINARY_DIR}/build_direct
    -P "${CMINUS_ROOT}/test/CMakeLists.txt")
set_tests_properties(build_direct_no_cache PROPERTIES TIMEOUT 120 LABELS "build")

# 系统链接器：调用系统 cc 并检查缺失时的诊断。
add_test(NAME link_system_driver COMMAND ${CMAKE_COMMAND}
    -DCMINUS_RUN_SYSLINK=1
    -DCMINUS_COMPILER=$<TARGET_FILE:c-->
    -DCMINUS_RUNTIME_LIB=$<TARGET_FILE:cminus_rt>
    -DCMINUS_STD_SRC=${CMINUS_ROOT}/std
    -DCMINUS_SOURCE=${CMINUS_ROOT}/test/e2e/arith.c--
    -DCMINUS_WORKDIR=${CMAKE_BINARY_DIR}/link_system
    -P "${CMINUS_ROOT}/test/CMakeLists.txt")
set_tests_properties(link_system_driver PROPERTIES TIMEOUT 120 LABELS "build")

endif()

file(WRITE "${CMAKE_BINARY_DIR}/run_tests.in" [=[
#!/bin/sh
set -eu
cd "@CMAKE_BINARY_DIR@"
"@CMAKE_CTEST_COMMAND@" --output-on-failure --test-dir "@CMAKE_BINARY_DIR@" "$@"
]=])
configure_file(
    "${CMAKE_BINARY_DIR}/run_tests.in"
    "${CMAKE_BINARY_DIR}/run_tests.sh"
    @ONLY
)
file(CHMOD "${CMAKE_BINARY_DIR}/run_tests.sh"
    PERMISSIONS OWNER_READ OWNER_WRITE OWNER_EXECUTE GROUP_READ GROUP_EXECUTE WORLD_READ WORLD_EXECUTE
)

add_custom_target(check
    COMMAND "${CMAKE_CTEST_COMMAND}" --output-on-failure --test-dir "${CMAKE_BINARY_DIR}"
    DEPENDS c--
    WORKING_DIRECTORY "${CMAKE_BINARY_DIR}"
    COMMENT "运行 C-- 前端测试"
    VERBATIM
)

message(STATUS "C-- 测试工程已配置")
message(STATUS "  编译器目标: c--")
message(STATUS "  测试目录:   ${CMINUS_ROOT}/test")
message(STATUS "  运行测试:   cmake --build ${CMAKE_BINARY_DIR} --target check")
message(STATUS "              或 ${CMAKE_BINARY_DIR}/run_tests.sh")

find_package(Threads REQUIRED)
add_executable(runtime_test "${CMINUS_ROOT}/test/runtime_test.cpp")
target_link_libraries(runtime_test PRIVATE Threads::Threads)
add_test(NAME runtime COMMAND runtime_test)
add_dependencies(check runtime_test)

add_executable(runtime_bench "${CMINUS_ROOT}/test/runtime_bench.cpp")
target_link_libraries(runtime_bench PRIVATE Threads::Threads)
target_compile_options(runtime_bench PRIVATE -O2)

# Release 构建中也保持检查生效：旧的运行时测试依赖 assert()。
target_compile_options(runtime_test PRIVATE -UNDEBUG)
set_tests_properties(runtime PROPERTIES TIMEOUT 20 LABELS runtime)
add_executable(runtime_cases "${CMINUS_ROOT}/test/runtime_cases.cpp")
target_link_libraries(runtime_cases PRIVATE Threads::Threads)
add_dependencies(check runtime_cases)
foreach(_case gc_graph gc_barrier gc_buffer gc_zero timer await_race
        cancel_cleanup foreign_handle cross_scheduler shutdown group_failure
        cleanup_errors atomic_fairness stackful_nested await_cancel_boundary heap_detach invalid_await blocking_handoff native_return_under_load compute_checkpoint language_slice_fairness atomic_watch_boundary language_parallel stackful_capacity_queue)
    add_test(NAME runtime_${_case} COMMAND runtime_cases ${_case})
    set_tests_properties(runtime_${_case} PROPERTIES TIMEOUT 5 LABELS runtime)
endforeach()
foreach(_case gc_size_edges gc_interior_edge gc_mark_store gc_barrier_buffer gc_p_buffer gc_wide_chain gc_mutator_chunks gc_oversize
        stack_overflow stack_map_edges stack_guard_syscall stack_off_language stack_parked_root stack_safepoint_collect
        entry_relocation status_flow sched_wait_edges sched_event_waiters sched_migration gc_per_g_parking sched_cancel_crowd sched_language_exceptions sched_zero group_boundaries atomic_boundaries cleanup_depth)
    add_test(NAME runtime_${_case} COMMAND runtime_cases ${_case})
    set_tests_properties(runtime_${_case} PROPERTIES TIMEOUT 15 LABELS runtime)
endforeach()

add_executable(stack_large_regression "${CMINUS_ROOT}/test/stress/stack_large_repro.cpp")
target_link_libraries(stack_large_regression PRIVATE Threads::Threads)
target_compile_options(stack_large_regression PRIVATE -O2 -fno-omit-frame-pointer)
# 栈搬迁会改写保存的 rbp（帧指针链），与 cminus_rt 一致，测试目标也必须保留帧指针；
# 否则 gcc -O2 会把 rbp 当作通用寄存器，搬迁时其中的普通栈地址被错误地再次平移。
foreach(_target runtime_test runtime_cases runtime_bench)
    target_compile_options(${_target} PRIVATE -fno-omit-frame-pointer)
endforeach()
if(APPLE AND CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    foreach(_target runtime_test runtime_cases runtime_bench stack_large_regression)
        target_compile_options(${_target} PRIVATE -fno-stack-check)
    endforeach()
endif()
if(WIN32)
    foreach(_target runtime_test runtime_cases runtime_bench stack_large_regression)
        target_link_libraries(${_target} PRIVATE ws2_32)
        target_sources(${_target} PRIVATE "${CMINUS_ROOT}/src/runtime/chkstk_win.cpp")
    endforeach()
    if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
        foreach(_target runtime_test runtime_cases runtime_bench stack_large_regression)
            target_compile_options(${_target} PRIVATE -fno-stack-check -fno-stack-protector)
        endforeach()
    endif()
endif()
# C ABI 适配库与“手写生成代码”测试。
include("${CMINUS_ROOT}/src/runtime/cabi/cabi.cmake")
cminus_add_rt_library("${CMINUS_ROOT}")
add_dependencies(c-- cminus_rt)
add_executable(cabi_test "${CMINUS_ROOT}/test/cabi_test.cpp")
target_link_libraries(cabi_test PRIVATE cminus_rt)
target_compile_options(cabi_test PRIVATE -O0 -fno-omit-frame-pointer)
if(APPLE AND CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    target_compile_options(cabi_test PRIVATE -fno-stack-check)
endif()
if(WIN32 AND CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
    target_compile_options(cabi_test PRIVATE -fno-stack-check -fno-stack-protector)
endif()
add_test(NAME runtime_cabi COMMAND cabi_test)
set_tests_properties(runtime_cabi PROPERTIES TIMEOUT 30 LABELS runtime)
if(WIN32)
    # Low worker counts reliably exercised g0 guard growth and SEH failures.
    foreach(_workers 1 2)
        add_test(NAME runtime_cabi_workers_${_workers} COMMAND cabi_test)
        set_tests_properties(runtime_cabi_workers_${_workers} PROPERTIES
            TIMEOUT 30 LABELS runtime ENVIRONMENT "CMINUS_WORKERS=${_workers}")
    endforeach()
endif()
add_dependencies(check cabi_test)

add_test(NAME runtime_stack_large COMMAND stack_large_regression)
set_tests_properties(runtime_stack_large PROPERTIES TIMEOUT 20 LABELS runtime)
add_dependencies(check stack_large_regression)

# 语法、语义拒绝、语言级 GC 压力和调度正确性。性能探针由 test/extreme/run.py --mode all 另跑。
add_test(NAME extreme_lang COMMAND python3 "${CMINUS_ROOT}/test/extreme/run.py"
    --compiler $<TARGET_FILE:c--> --mode lang)
set_tests_properties(extreme_lang PROPERTIES TIMEOUT 180 LABELS extreme)

# Failure injection is isolated from the production runtime and compiler path.
cminus_add_rt_library("${CMINUS_ROOT}" cminus_rt_fault)
target_compile_definitions(cminus_rt_fault PRIVATE CMINUS_RUNTIME_TESTING=1)
set_target_properties(cminus_rt_fault PROPERTIES ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/fault-runtime")
add_custom_target(error_flow_compiler ALL
    COMMAND ${CMAKE_COMMAND} -E copy "$<TARGET_FILE:c-->" "${CMAKE_BINARY_DIR}/fault-runtime/$<TARGET_FILE_NAME:c-->"
    DEPENDS c-- cminus_rt_fault)
foreach(_case spawn_go spawn_alloc spawn_await spawn_group spawn_group_partial await_caught wait_caught wait_chain native_caught native_alloc native_chain entry_chain timer_caught main_failure)
    foreach(_workers 1 4)
        add_test(NAME runtime_error_${_case}_${_workers} COMMAND ${CMAKE_COMMAND}
            -DCMINUS_RUN_E2E=1
            "-DCMINUS_COMPILER=${CMAKE_BINARY_DIR}/fault-runtime/$<TARGET_FILE_NAME:c-->"
            "-DCMINUS_SOURCE=${CMINUS_ROOT}/test/error_flow/${_case}.c--"
            "-DCMINUS_WORKDIR=${CMAKE_BINARY_DIR}/error-flow/${_case}-${_workers}"
            -P "${CMINUS_ROOT}/test/CMakeLists.txt")
        string(REGEX REPLACE "_.*" "" _fault "${_case}")
        if(_case STREQUAL "spawn_alloc" OR _case STREQUAL "native_alloc")
            set(_fault "${_case}")
        endif()
        set(_nth 1)
        if(_case STREQUAL "entry_chain" OR _case STREQUAL "spawn_group_partial")
            set(_nth 2)
        endif()
        set_tests_properties(runtime_error_${_case}_${_workers} PROPERTIES LABELS "runtime;error_flow"
            TIMEOUT 60 ENVIRONMENT "CMINUS_TEST_FAULT=${_fault};CMINUS_TEST_FAULT_NTH=${_nth};CMINUS_WORKERS=${_workers}")
    endforeach()
endforeach()

add_dependencies(check error_flow_compiler)

if(UNIX OR WIN32)
    add_executable(preempt_signal_test "${CMINUS_ROOT}/test/preempt_signal_test.cpp")
    target_link_libraries(preempt_signal_test PRIVATE Threads::Threads)
    target_compile_options(preempt_signal_test PRIVATE -UNDEBUG)
    add_dependencies(check preempt_signal_test)
    add_test(NAME runtime_preempt_signal COMMAND preempt_signal_test)
    set_tests_properties(runtime_preempt_signal PROPERTIES TIMEOUT 5 LABELS runtime)
    if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64|arm64|aarch64|ARM64)$")
        if(APPLE)
            target_compile_options(preempt_signal_test PRIVATE -fno-stack-check)
        endif()
        add_test(NAME runtime_async_preemption COMMAND preempt_signal_test async)
        set_tests_properties(runtime_async_preemption PROPERTIES TIMEOUT 10 LABELS runtime)
        add_test(NAME runtime_async_preemption_generated COMMAND ${CMAKE_COMMAND}
            -DCMINUS_RUN_E2E=1
            "-DCMINUS_COMPILER=${CMAKE_BINARY_DIR}/fault-runtime/$<TARGET_FILE_NAME:c-->"
            "-DCMINUS_SOURCE=${CMINUS_ROOT}/test/async_preemption/generated.c--"
            "-DCMINUS_WORKDIR=${CMAKE_BINARY_DIR}/async-preemption"
            -P "${CMINUS_ROOT}/test/CMakeLists.txt")
        set_tests_properties(runtime_async_preemption_generated PROPERTIES
            TIMEOUT 30 LABELS runtime ENVIRONMENT "CMINUS_WORKERS=1;CMINUS_TEST_ASYNC_ONLY=1")
    endif()
endif()

# Keep compact-value GC and poll publication checks in the regular suite.
foreach(_case var_value var_gc poll_request)
    add_executable(${_case}_test "${CMINUS_ROOT}/test/${_case}_test.cpp")
    target_link_libraries(${_case}_test PRIVATE Threads::Threads)
    target_compile_options(${_case}_test PRIVATE -UNDEBUG)
    add_test(NAME ${_case} COMMAND ${_case}_test)
    set_tests_properties(${_case} PROPERTIES TIMEOUT 30 LABELS runtime)
    add_dependencies(check ${_case}_test)
endforeach()

add_test(NAME e2e_canceller_always COMMAND ${CMAKE_COMMAND}
    -DCMINUS_RUN_E2E=1 -DCMINUS_COMPILER=$<TARGET_FILE:c-->
    -DCMINUS_SOURCE=${CMINUS_ROOT}/test/e2e/canceller_timeout.c--
    -DCMINUS_EXTRA_ARGS=--safepoints=always
    -DCMINUS_WORKDIR=${CMAKE_BINARY_DIR}/always-artifacts
    -P ${CMINUS_ROOT}/test/CMakeLists.txt)
set_tests_properties(e2e_canceller_always PROPERTIES TIMEOUT 30 LABELS e2e
    ENVIRONMENT "CMINUS_WORKERS=1")

add_executable(async_codegen_test "${CMINUS_ROOT}/test/async_codegen_test.cpp"
    "${CMINUS_ROOT}/src/backend/ir/IR.cpp" "${CMINUS_ROOT}/src/backend/Data.cpp"
    "${CMINUS_ROOT}/src/backend/x64/Asm.cpp" "${CMINUS_ROOT}/src/backend/x64/CodeGen.cpp"
    "${CMINUS_ROOT}/src/backend/arm64/Asm.cpp" "${CMINUS_ROOT}/src/backend/arm64/CodeGen.cpp")
target_compile_options(async_codegen_test PRIVATE -UNDEBUG)
add_test(NAME async_codegen COMMAND async_codegen_test)
set_tests_properties(async_codegen PROPERTIES TIMEOUT 30 LABELS objfmt)
add_dependencies(check async_codegen_test)

# These header-only runtime tests enter movable language stacks too. Keep the
# same frame-pointer and Windows stack-probe/link setup as runtime_cases.
foreach(_target preempt_signal_test var_gc_test poll_request_test)
    if(TARGET ${_target})
        target_compile_options(${_target} PRIVATE -fno-omit-frame-pointer)
        if(APPLE AND CMAKE_CXX_COMPILER_ID MATCHES "Clang")
            target_compile_options(${_target} PRIVATE -fno-stack-check)
        endif()
        if(WIN32)
            target_link_libraries(${_target} PRIVATE ws2_32)
            target_sources(${_target} PRIVATE "${CMINUS_ROOT}/src/runtime/chkstk_win.cpp")
            if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
                target_compile_options(${_target} PRIVATE -fno-stack-check -fno-stack-protector)
            endif()
        endif()
    endif()
endforeach()
