cmake_minimum_required(VERSION 3.29)

# test/CMakeLists.txt — 独立测试工程（与根 CMakeLists 分开）
#
#   cmake -B build-test -S test
#   cmake --build build-test -j
#   ctest --test-dir build-test --output-on-failure
#
# 原生产物：macos/linux/windows 的 x86-64 与 arm64（可执行文件需在对应宿主上链接）；e2e 用 --type=cli。

# 与根工程一致：未指定时用 RelWithDebInfo，避免测试编译器落在无优化构建上。
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE RelWithDebInfo CACHE STRING "构建类型" FORCE)
endif()

if(NOT CMINUS_RUN_ONE AND NOT CMINUS_RUN_E2E AND NOT CMINUS_RUN_BUILD AND NOT CMINUS_RUN_DIRECT
   AND NOT CMINUS_RUN_DEEP_IDIOM AND NOT CMINUS_RUN_DEFAULT_CODEGEN)
    project(cminus_tests LANGUAGES CXX)
endif()

# ---------------------------------------------------------------------------
# 平台目标名 → --platform / --arch
# ---------------------------------------------------------------------------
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
# deep-optimize 位运算惯用法：--deep-optimize 编译后目标文件须含 rorl/roll，
# 并运行可执行文件核对语义（仅 macOS x86-64 原生产物）。
# ---------------------------------------------------------------------------
if(CMINUS_RUN_DEEP_IDIOM)
    if(NOT CMINUS_COMPILER OR NOT CMINUS_SOURCE OR NOT CMINUS_WORKDIR)
        message(FATAL_ERROR "CMINUS_RUN_DEEP_IDIOM 需要 CMINUS_COMPILER、CMINUS_SOURCE、CMINUS_WORKDIR")
    endif()
    file(MAKE_DIRECTORY "${CMINUS_WORKDIR}")
    set(_obj "${CMINUS_WORKDIR}/deep_bit_idiom.o")
    set(_exe "${CMINUS_WORKDIR}/deep_bit_idiom")
    execute_process(
        COMMAND "${CMINUS_COMPILER}" --type=obj --deep-optimize "${CMINUS_SOURCE}" -o "${_obj}"
        RESULT_VARIABLE _crv OUTPUT_VARIABLE _cout ERROR_VARIABLE _cerr)
    if(NOT _crv EQUAL 0)
        message(FATAL_ERROR "deep-optimize 目标文件编译失败 exit=${_crv}\n${_cout}${_cerr}")
    endif()
    execute_process(
        COMMAND objdump -d "${_obj}"
        RESULT_VARIABLE _drv OUTPUT_VARIABLE _disasm ERROR_VARIABLE _derr)
    if(NOT _drv EQUAL 0)
        message(FATAL_ERROR "objdump 失败\n${_derr}")
    endif()
    string(FIND "${_disasm}" "rorl" _ror_pos)
    string(FIND "${_disasm}" "roll" _rol_pos)
    if(_ror_pos EQUAL -1 AND _rol_pos EQUAL -1)
        message(FATAL_ERROR "deep-optimize 后未见到 rorl/roll\n${_disasm}")
    endif()
    if(_ror_pos EQUAL -1)
        message(FATAL_ERROR "deep-optimize 后缺少 rorl（右旋）\n${_disasm}")
    endif()
    if(_rol_pos EQUAL -1)
        message(FATAL_ERROR "deep-optimize 后缺少 roll（左旋）\n${_disasm}")
    endif()
    execute_process(
        COMMAND "${CMINUS_COMPILER}" --type=cli --deep-optimize "${CMINUS_SOURCE}" -o "${_exe}"
        RESULT_VARIABLE _crv2 OUTPUT_VARIABLE _cout2 ERROR_VARIABLE _cerr2)
    if(NOT _crv2 EQUAL 0)
        message(FATAL_ERROR "deep-optimize 可执行文件编译失败 exit=${_crv2}\n${_cout2}${_cerr2}")
    endif()
    execute_process(
        COMMAND "${_exe}"
        WORKING_DIRECTORY "${CMINUS_WORKDIR}"
        RESULT_VARIABLE _rv OUTPUT_VARIABLE _out ERROR_VARIABLE _err
        ENCODING UTF-8)
    if(NOT _rv EQUAL 0)
        message(FATAL_ERROR "deep_bit_idiom 运行失败 exit=${_rv}\n${_out}${_err}")
    endif()
    string(STRIP "${_out}" _out_strip)
    if(NOT _out_strip STREQUAL "ok")
        message(FATAL_ERROR "deep_bit_idiom 输出不符: '${_out_strip}'")
    endif()
    return()
endif()

# ---------------------------------------------------------------------------
# 默认路径代码质量：常量移位立即数、内联后热环不再每轮 cm_exc_pending、定长数组直接寻址。
# ---------------------------------------------------------------------------
if(CMINUS_RUN_DEFAULT_CODEGEN)
    if(NOT CMINUS_COMPILER OR NOT CMINUS_SOURCE OR NOT CMINUS_WORKDIR)
        message(FATAL_ERROR "CMINUS_RUN_DEFAULT_CODEGEN 需要 CMINUS_COMPILER、CMINUS_SOURCE、CMINUS_WORKDIR")
    endif()
    file(MAKE_DIRECTORY "${CMINUS_WORKDIR}")
    set(_obj "${CMINUS_WORKDIR}/opt_codegen.o")
    set(_exe "${CMINUS_WORKDIR}/opt_codegen")
    execute_process(
        COMMAND "${CMINUS_COMPILER}" --type=obj "${CMINUS_SOURCE}" -o "${_obj}"
        RESULT_VARIABLE _crv OUTPUT_VARIABLE _cout ERROR_VARIABLE _cerr)
    if(NOT _crv EQUAL 0)
        message(FATAL_ERROR "默认目标文件编译失败 exit=${_crv}\n${_cout}${_cerr}")
    endif()
    execute_process(
        COMMAND objdump -d "${_obj}"
        RESULT_VARIABLE _drv OUTPUT_VARIABLE _disasm ERROR_VARIABLE _derr)
    if(NOT _drv EQUAL 0)
        message(FATAL_ERROR "objdump 失败\n${_derr}")
    endif()
    string(FIND "${_disasm}" "shll	$0x5" _shl_pos)
    if(_shl_pos EQUAL -1)
        string(FIND "${_disasm}" "shll $0x5" _shl_pos)
    endif()
    if(_shl_pos EQUAL -1)
        message(FATAL_ERROR "默认路径未见立即数左移\n${_disasm}")
    endif()
    string(FIND "${_disasm}" "cm_exc_pending" _pending_pos)
    # 热环在内联后不应再每轮探测；目标文件里仍可能有入口/分配后的探测。
    string(REGEX MATCHALL "cm_exc_pending" _pending_hits "${_disasm}")
    list(LENGTH _pending_hits _pending_count)
    if(_pending_count GREATER 8)
        message(FATAL_ERROR "默认路径异常探测过多: ${_pending_count}\n${_disasm}")
    endif()
    string(FIND "${_disasm}" "rorl" _ror_pos)
    string(FIND "${_disasm}" "roll" _rol_pos)
    if(_ror_pos EQUAL -1 AND _rol_pos EQUAL -1)
        message(FATAL_ERROR "默认路径未见到 rorl/roll\n${_disasm}")
    endif()
    string(FIND "${_disasm}" "paddd" _paddd_pos)
    if(_paddd_pos EQUAL -1)
        message(FATAL_ERROR "默认路径未见到整数 SIMD paddd\n${_disasm}")
    endif()
    execute_process(
        COMMAND "${CMINUS_COMPILER}" --type=cli "${CMINUS_SOURCE}" -o "${_exe}"
        RESULT_VARIABLE _crv2 OUTPUT_VARIABLE _cout2 ERROR_VARIABLE _cerr2)
    if(NOT _crv2 EQUAL 0)
        message(FATAL_ERROR "默认可执行文件编译失败 exit=${_crv2}\n${_cout2}${_cerr2}")
    endif()
    execute_process(
        COMMAND "${_exe}"
        WORKING_DIRECTORY "${CMINUS_WORKDIR}"
        RESULT_VARIABLE _rv OUTPUT_VARIABLE _out ERROR_VARIABLE _err
        ENCODING UTF-8)
    if(NOT _rv EQUAL 0)
        message(FATAL_ERROR "opt_codegen 运行失败 exit=${_rv}\n${_out}${_err}")
    endif()
    string(STRIP "${_out}" _out_strip)
    if(NOT _out_strip STREQUAL "ok")
        message(FATAL_ERROR "opt_codegen 输出不符: '${_out_strip}'")
    endif()
    return()
endif()

# ---------------------------------------------------------------------------
# e2e：编译（原生可执行文件）→ 运行 → 比对 .expect / 可选 .diag
# .expect 第一行是退出码，其余是标准输出（精确匹配）。
# ---------------------------------------------------------------------------
if(CMINUS_RUN_E2E)
    if(NOT CMINUS_COMPILER OR NOT CMINUS_SOURCE OR NOT CMINUS_WORKDIR)
        message(FATAL_ERROR "CMINUS_RUN_E2E 需要 CMINUS_COMPILER、CMINUS_SOURCE、CMINUS_WORKDIR")
    endif()
    get_filename_component(_name "${CMINUS_SOURCE}" NAME_WE)
    get_filename_component(_dir "${CMINUS_SOURCE}" DIRECTORY)
    set(_exe "${CMINUS_WORKDIR}/${_name}")
    if(WIN32)
        string(APPEND _exe ".exe")
    endif()
    file(MAKE_DIRECTORY "${CMINUS_WORKDIR}")
    set(_e2e_extra)
    if(CMINUS_EXTRA_ARGS)
        separate_arguments(_e2e_extra UNIX_COMMAND "${CMINUS_EXTRA_ARGS}")
    endif()
    if(EXISTS "${_dir}/${_name}.args")
        file(READ "${_dir}/${_name}.args" _file_args)
        string(STRIP "${_file_args}" _file_args)
        separate_arguments(_from_file UNIX_COMMAND "${_file_args}")
        list(APPEND _e2e_extra ${_from_file})
    endif()
    execute_process(
        COMMAND "${CMINUS_COMPILER}" --type=cli ${_e2e_extra} "${CMINUS_SOURCE}" -o "${_exe}"
        RESULT_VARIABLE _crv OUTPUT_VARIABLE _cout ERROR_VARIABLE _cerr
        ENCODING UTF-8
    )
    if(NOT _crv EQUAL 0)
        message(FATAL_ERROR "编译失败 exit=${_crv}\n${_cout}${_cerr}")
    endif()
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
    set(_expect_file "${_dir}/${_name}.expect")
    if(EXISTS "${_dir}/${_name}.expect.${CMAKE_HOST_SYSTEM_NAME}")
        set(_expect_file "${_dir}/${_name}.expect.${CMAKE_HOST_SYSTEM_NAME}")
    endif()
    if(NOT EXISTS "${_expect_file}")
        message(FATAL_ERROR "缺少期望文件: ${_expect_file}")
    endif()
    file(READ "${_expect_file}" _expect)
    string(REPLACE "\r\n" "\n" _expect "${_expect}")
    string(REPLACE "\r" "\n" _expect "${_expect}")
    string(REPLACE "\r\n" "\n" _out "${_out}")
    string(REPLACE "\r" "\n" _out "${_out}")
    # 只剥第一行退出码。不要用 REGEX REPLACE "^[0-9]+"：在部分 CMake 上
    # ^ 会匹配每一行行首，把「纯数字的 stdout 行」一并删掉。
    string(FIND "${_expect}" "\n" _nl_pos)
    if(_nl_pos EQUAL -1)
        set(_expect_code "${_expect}")
        set(_expect_out "")
    else()
        string(SUBSTRING "${_expect}" 0 ${_nl_pos} _expect_code)
        math(EXPR _out_start "${_nl_pos} + 1")
        string(SUBSTRING "${_expect}" ${_out_start} -1 _expect_out)
    endif()
    if(NOT _expect_code MATCHES "^[0-9]+$")
        message(FATAL_ERROR "期望文件第一行必须是退出码数字: ${_expect_file}\n首行=[${_expect_code}]")
    endif()
    if(NOT "${_rv}" STREQUAL "${_expect_code}")
        message(FATAL_ERROR "退出码 ${_rv}，期望 ${_expect_code}\nstdout:\n${_out}\nstderr:\n${_err}")
    endif()
    if(NOT "${_out}" STREQUAL "${_expect_out}")
        message(FATAL_ERROR "标准输出不一致\n--- 实际 ---\n${_out}\n--- 期望 ---\n${_expect_out}")
    endif()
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
# 单文件：编译成功，或期望前端以 exit 1 拒绝（名字含 _err_）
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
    if(NOT CMINUS_EXTRA_ARGS MATCHES "(^| )(-o|--check|--type=)( |$)")
        if(NOT CMINUS_OUTPUT_DIR)
            set(CMINUS_OUTPUT_DIR "${CMAKE_CURRENT_LIST_DIR}/../build/test-artifacts")
        endif()
        file(MAKE_DIRECTORY "${CMINUS_OUTPUT_DIR}")
        get_filename_component(_out_name "${CMINUS_SOURCE}" NAME_WE)
        list(APPEND _cmd -o "${CMINUS_OUTPUT_DIR}/${_out_name}")
    endif()
    execute_process(COMMAND ${_cmd} RESULT_VARIABLE _rv OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
    set(_combined "${_out}${_err}")
    if(_combined)
        message(STATUS "${_combined}")
    endif()
    if(CMINUS_EXPECT_FAIL)
        if(NOT "${_rv}" STREQUAL "1")
            message(FATAL_ERROR "${CMINUS_SOURCE} 应当以诊断拒绝，实际 exit=${_rv}\n${_combined}")
        endif()
    else()
        if(NOT _rv EQUAL 0)
            message(FATAL_ERROR "${CMINUS_SOURCE} 应当成功，实际 exit=${_rv}\n${_combined}")
        endif()
    endif()
    return()
endif()

# ---------------------------------------------------------------------------
# c-- build 项目夹具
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
    set(_app_exe "${CMINUS_WORKDIR}/build/bin/app")
    set(_tool_exe "${CMINUS_WORKDIR}/build/bin/tool")
    if(WIN32)
        string(APPEND _app_exe ".exe")
        string(APPEND _tool_exe ".exe")
    endif()
    execute_process(COMMAND "${_app_exe}"
        WORKING_DIRECTORY "${CMINUS_WORKDIR}"
        RESULT_VARIABLE _rv OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
    if(NOT _rv EQUAL 0 OR NOT "${_out}" STREQUAL "v 42\n")
        message(FATAL_ERROR "产物输出不一致 exit=${_rv}\n--- 实际 ---\n${_out}${_err}\n--- 期望 ---\nv 42")
    endif()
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
    execute_process(COMMAND "${CMINUS_COMPILER}" build tool
        WORKING_DIRECTORY "${CMINUS_WORKDIR}"
        RESULT_VARIABLE _rv OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
    if(NOT _rv EQUAL 0 OR EXISTS "${_tool_exe}")
        message(FATAL_ERROR "check 目标行为不正确 exit=${_rv}\n${_out}${_err}")
    endif()
    # 多目标构建：每个目标在独立进程中执行，父进程持锁并通过环境变量避免子进程重入锁。
    execute_process(COMMAND "${CMINUS_COMPILER}" build app tool
        WORKING_DIRECTORY "${CMINUS_WORKDIR}"
        RESULT_VARIABLE _rv OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
    if(NOT _rv EQUAL 0)
        message(FATAL_ERROR "多目标 c-- build 失败 exit=${_rv}\n${_out}${_err}")
    endif()
    execute_process(COMMAND "${_app_exe}"
        WORKING_DIRECTORY "${CMINUS_WORKDIR}"
        RESULT_VARIABLE _rv OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
    if(NOT _rv EQUAL 0 OR NOT "${_out}" STREQUAL "v 42\n")
        message(FATAL_ERROR "多目标构建产物输出不一致 exit=${_rv}\n${_out}${_err}")
    endif()
    return()
endif()

if(CMINUS_RUN_DIRECT)
    if(NOT CMINUS_COMPILER OR NOT CMINUS_PROJECT OR NOT CMINUS_WORKDIR)
        message(FATAL_ERROR "CMINUS_RUN_DIRECT 需要 CMINUS_COMPILER、CMINUS_PROJECT、CMINUS_WORKDIR")
    endif()
    file(REMOVE_RECURSE "${CMINUS_WORKDIR}")
    file(COPY "${CMINUS_PROJECT}/" DESTINATION "${CMINUS_WORKDIR}")
    execute_process(COMMAND "${CMINUS_COMPILER}" --type=cli app/main.c-- -o "${CMINUS_WORKDIR}/direct_app"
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
    set(_direct_exe "${CMINUS_WORKDIR}/direct_app")
    if(WIN32)
        string(APPEND _direct_exe ".exe")
    endif()
    execute_process(COMMAND "${_direct_exe}"
        WORKING_DIRECTORY "${CMINUS_WORKDIR}"
        RESULT_VARIABLE _rv OUTPUT_VARIABLE _out ERROR_VARIABLE _err)
    if(NOT _rv EQUAL 0 OR NOT "${_out}" STREQUAL "v 42\n")
        message(FATAL_ERROR "直接编译产物输出不一致 exit=${_rv}\n${_out}${_err}")
    endif()
    return()
endif()

# ---------------------------------------------------------------------------
# 正式配置：编译器 + 测试注册
# ---------------------------------------------------------------------------
if(WIN32)
    set(CMAKE_CXX_STANDARD 17)
else()
    set(CMAKE_CXX_STANDARD 14)
endif()
set(CMAKE_CXX_STANDARD_REQUIRED ON)
get_filename_component(CMINUS_ROOT "${CMAKE_CURRENT_LIST_DIR}/.." ABSOLUTE)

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
            OUTPUT_VARIABLE CMINUS_MACOS_SDK ERROR_VARIABLE CMINUS_XCRUN_SDK_ERR
            OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_STRIP_TRAILING_WHITESPACE
            RESULT_VARIABLE CMINUS_XCRUN_SDK_RC)
        execute_process(
            COMMAND "${CMINUS_XCRUN}" --sdk macosx --show-sdk-version
            OUTPUT_VARIABLE CMINUS_MACOS_SDK_VERSION ERROR_VARIABLE CMINUS_XCRUN_VER_ERR
            OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_STRIP_TRAILING_WHITESPACE
            RESULT_VARIABLE CMINUS_XCRUN_VER_RC)
    endif()
    if(NOT CMINUS_XCRUN OR NOT CMINUS_HOST_LD
       OR NOT CMINUS_XCRUN_SDK_RC EQUAL 0 OR NOT IS_DIRECTORY "${CMINUS_MACOS_SDK}"
       OR NOT CMINUS_XCRUN_VER_RC EQUAL 0 OR CMINUS_MACOS_SDK_VERSION STREQUAL "")
        message(FATAL_ERROR "macOS 链接依赖不完整，无法配置测试工程（需要 xcrun + ld + SDK）。")
    endif()
elseif(UNIX)
    cminus_require_program(CMINUS_HOST_CC cc)
    cminus_require_program(CMINUS_HOST_LD ld)
    if(NOT CMINUS_HOST_CC OR NOT CMINUS_HOST_LD)
        message(FATAL_ERROR "找不到系统 cc/ld，无法配置测试工程。")
    endif()
endif()

aux_source_directory("${CMINUS_ROOT}/src/lexer" LEXER_SRCS)
aux_source_directory("${CMINUS_ROOT}/src/parse" PARSE_SRCS)
aux_source_directory("${CMINUS_ROOT}/src/exception" EXCEPTION_SRCS)
aux_source_directory("${CMINUS_ROOT}/src/backend/Target" TARGET_SRCS)
aux_source_directory("${CMINUS_ROOT}/src/backend/CodeGen" CODEGEN_SRCS)
aux_source_directory("${CMINUS_ROOT}/src/backend/SelectionDAG" SELECTIONDAG_SRCS)
aux_source_directory("${CMINUS_ROOT}/src/backend/IRTranslator" IRTRANSLATOR_SRCS)
aux_source_directory("${CMINUS_ROOT}/src/backend/Passes" PASSES_SRCS)
aux_source_directory("${CMINUS_ROOT}/src/backend/X86" X86_SRCS)
aux_source_directory("${CMINUS_ROOT}/src/backend/AArch64" ARM64_SRCS)
aux_source_directory("${CMINUS_ROOT}/src/backend/MC" MC_SRCS)
aux_source_directory("${CMINUS_ROOT}/src/build" BUILD_SRCS)
aux_source_directory("${CMINUS_ROOT}/src/irgen" IRGEN_SRCS)
aux_source_directory("${CMINUS_ROOT}/src/ir" LIBIR_SRCS)

add_executable(c--
    "${CMINUS_ROOT}/src/main.cpp"
    ${LEXER_SRCS} ${PARSE_SRCS} ${EXCEPTION_SRCS}
    "${CMINUS_ROOT}/src/backend/Driver.cpp"
    ${TARGET_SRCS} ${CODEGEN_SRCS} ${SELECTIONDAG_SRCS} ${IRTRANSLATOR_SRCS}
    ${PASSES_SRCS} ${X86_SRCS} ${ARM64_SRCS} ${MC_SRCS} ${BUILD_SRCS} ${IRGEN_SRCS} ${LIBIR_SRCS})
target_compile_definitions(c-- PRIVATE CMINUS_STD_DIR="${CMINUS_ROOT}/std")
target_include_directories(c-- PRIVATE "${CMINUS_ROOT}/src")
# 测试工程也提供编译器本体 sanitizer（不插桩测试运行库/生成的程序）。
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
if(CMINUS_SANITIZE)
    target_compile_options(c-- PRIVATE -fsanitize=${CMINUS_SANITIZE} -fno-omit-frame-pointer)
    target_link_options(c-- PRIVATE -fsanitize=${CMINUS_SANITIZE})
endif()
# 宿主运行时库与生成程序链接使用的 sanitizer。与 CMINUS_SANITIZE 独立：
# 前者插桩 libcminus_rt.a 并让生成程序链接 sanitizer 运行时，后者只插桩编译器。
set(CMINUS_RUNTIME_SANITIZE "" CACHE STRING
    "宿主运行时库与生成程序链接的 sanitizer：address 等，空表示关闭")
if(WIN32 AND CMINUS_RUNTIME_SANITIZE MATCHES "thread")
    message(FATAL_ERROR
        "Windows/MSYS2 工具链没有可用的 TSan 运行时，不能设置 "
        "CMINUS_RUNTIME_SANITIZE=thread。\n"
        "  MSYS2 Clang 对 Windows 目标不支持 -fsanitize=thread，"
        "MinGW GCC 也没有 libtsan。\n"
        "  Windows 仍可使用 address；TSan 门禁只在 Linux/macOS 运行。")
endif()
if(CMINUS_RUNTIME_SANITIZE)
    target_compile_definitions(c-- PRIVATE
        CMINUS_RUNTIME_SANITIZE="${CMINUS_RUNTIME_SANITIZE}")
    message(STATUS "宿主运行时与生成程序 sanitizer: ${CMINUS_RUNTIME_SANITIZE}"
                   "（生成的 C-- 源码仍不经过 clang 插桩）")
endif()

find_package(Threads REQUIRED)
add_library(cminus_runtime INTERFACE)
target_include_directories(cminus_runtime INTERFACE "${CMINUS_ROOT}/src")
target_link_libraries(cminus_runtime INTERFACE Threads::Threads)
if(APPLE AND CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    target_compile_options(cminus_runtime INTERFACE -fno-stack-check)
endif()
target_link_libraries(c-- PRIVATE cminus_runtime)

enable_testing()

function(cminus_add_watchdog_env test milliseconds)
    get_test_property(${test} ENVIRONMENT _env)
    if(_env)
        set(_env "${_env};CMINUS_WATCHDOG_MS=${milliseconds}")
    else()
        set(_env "CMINUS_WATCHDOG_MS=${milliseconds}")
    endif()
    set_tests_properties(${test} PROPERTIES ENVIRONMENT "${_env}")
endfunction()

# The standalone C++ tests share the runtime headers but have no generated
# frame map. Keep their support objects separate from production binaries.
add_library(runtime_test_support OBJECT runtime_async_stubs.cpp
    "${CMINUS_ROOT}/src/runtime/cabi/runtime_async_entry.cpp"
    "${CMINUS_ROOT}/src/runtime/cabi/stack_switch_arm64.cpp"
    "${CMINUS_ROOT}/src/runtime/HeapTls.cpp")
target_link_libraries(runtime_test_support PUBLIC cminus_runtime)
target_compile_features(runtime_test_support PUBLIC cxx_std_17)
target_compile_options(runtime_test_support PUBLIC -UNDEBUG -fno-omit-frame-pointer)
if(WIN32)
    target_link_libraries(runtime_test_support PUBLIC ws2_32 winmm ntdll)
endif()
foreach(_bin runtime_test runtime_cases runtime_bench runtime_idle_bench)
    add_executable(${_bin} ${_bin}.cpp)
    target_link_libraries(${_bin} PRIVATE runtime_test_support)
endforeach()
add_test(NAME runtime_core COMMAND runtime_test)
set_tests_properties(runtime_core PROPERTIES LABELS runtime TIMEOUT 120)
foreach(_case gc_graph gc_barrier gc_burst_allocate sched_inbox_backlog stack_map_edges completed_frame_scan completed_frame_scan_lifetime sched_soak sched_cpp_soak sched_deterministic multi_await gc_minor_generation gc_minor_stress gc_finalizer_weak_stress)
    add_test(NAME runtime_${_case} COMMAND runtime_cases ${_case})
    set_tests_properties(runtime_${_case} PROPERTIES LABELS runtime TIMEOUT 60)
endforeach()
# 这些用例成本很低，默认开启 GC 校验性全追踪和堆输出槽调试断言，
# 让写屏障/remembered set 的不变量进入常规回归。
set_tests_properties(runtime_gc_minor_generation runtime_gc_minor_stress
                     runtime_gc_finalizer_weak_stress
                     PROPERTIES ENVIRONMENT "CMINUS_GC_VERIFY=1")
cminus_add_watchdog_env(runtime_core 105000)
foreach(_case gc_graph gc_barrier gc_burst_allocate sched_inbox_backlog stack_map_edges completed_frame_scan completed_frame_scan_lifetime sched_soak sched_cpp_soak sched_deterministic gc_minor_generation gc_minor_stress gc_finalizer_weak_stress)
    cminus_add_watchdog_env(runtime_${_case} 45000)
endforeach()

include("${CMINUS_ROOT}/src/runtime/cabi/cabi.cmake")
cminus_add_rt_library("${CMINUS_ROOT}")
add_dependencies(c-- cminus_rt)
# 故障注入只编译进测试版运行时；正式 libcminus_rt.a 中不包含这些钩子。
# 产物放在独立目录，测试把编译器复制到那里后即可用这个运行时链接。
cminus_add_rt_library("${CMINUS_ROOT}" cminus_rt_fault)
target_compile_definitions(cminus_rt_fault PRIVATE CMINUS_RUNTIME_TESTING)
set_target_properties(cminus_rt_fault PROPERTIES
    ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/fault-runtime")
# Driver 在编译器同目录查找 libcminus_rt.a
add_custom_command(TARGET cminus_rt POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy $<TARGET_FILE:cminus_rt> ${CMAKE_BINARY_DIR}/libcminus_rt.a
    COMMENT "放置 libcminus_rt.a 到构建目录")

# C ABI 并发回归：任务与运行时栈协议来自手工生成的帧约定，保持帧指针。
add_executable(runtime_cabi_atomic_stress runtime_cabi_atomic_stress.cpp)
target_link_libraries(runtime_cabi_atomic_stress PRIVATE cminus_rt cminus_runtime)
target_compile_options(runtime_cabi_atomic_stress PRIVATE -O0 -fno-omit-frame-pointer)
add_test(NAME runtime_cabi_atomic_stress COMMAND runtime_cabi_atomic_stress)
set_tests_properties(runtime_cabi_atomic_stress PROPERTIES LABELS runtime TIMEOUT 120)
cminus_add_watchdog_env(runtime_cabi_atomic_stress 105000)

add_executable(runtime_io_bench runtime_io_bench.cpp)
target_link_libraries(runtime_io_bench PRIVATE cminus_rt cminus_runtime)

# .eh_frame 元数据单测：不依赖 otool/lldb，直接校验 CIE/FDE 规则与槽位。
add_executable(eh_frame_test eh_frame_test.cpp
    "${CMINUS_ROOT}/src/backend/MC/MCObject.cpp"
    "${CMINUS_ROOT}/src/backend/X86/X86MCCodeEmitter.cpp")
target_include_directories(eh_frame_test PRIVATE "${CMINUS_ROOT}/src")
add_test(NAME eh_frame_metadata COMMAND eh_frame_test)
set_tests_properties(eh_frame_metadata PROPERTIES TIMEOUT 60 LABELS "backend;eh_frame")

set(CMINUS_EXTRA_CHECK_DEPS "")
if(UNIX OR WIN32)
    find_package(Python3 COMPONENTS Interpreter REQUIRED)
    if(UNIX)
        add_executable(signal_conflict_test signal_conflict_test.cpp)
        list(APPEND CMINUS_EXTRA_CHECK_DEPS signal_conflict_test)
        target_link_libraries(signal_conflict_test PRIVATE runtime_test_support)
        foreach(_mode default ignored custom)
            add_test(NAME runtime_sigurg_${_mode}
                     COMMAND signal_conflict_test ${_mode})
            set_tests_properties(runtime_sigurg_${_mode} PROPERTIES
                TIMEOUT 30 LABELS "runtime;signal")
            cminus_add_watchdog_env(runtime_sigurg_${_mode} 25000)
        endforeach()
    endif()
    add_test(NAME fault_injection COMMAND ${Python3_EXECUTABLE}
        ${CMINUS_ROOT}/test/fault/run.py
        --compiler $<TARGET_FILE:c-->
        --fault-library $<TARGET_FILE:cminus_rt_fault>
        --workdir ${CMAKE_BINARY_DIR}/fault-runtime/fault-test)
    set_tests_properties(fault_injection PROPERTIES
        TIMEOUT 180 LABELS "runtime;fault")
    add_test(NAME diagnostics_watchdog COMMAND ${Python3_EXECUTABLE}
        ${CMINUS_ROOT}/test/diagnostics/run.py
        --compiler $<TARGET_FILE:c-->
        --workdir ${CMAKE_BINARY_DIR}/fault-runtime/diagnostics)
    set_tests_properties(diagnostics_watchdog PROPERTIES
        TIMEOUT 60 LABELS "runtime;diagnostics")
    find_program(CMINUS_FFI_CC NAMES cc clang gcc REQUIRED)
    add_test(NAME ffi_native COMMAND ${Python3_EXECUTABLE}
        ${CMINUS_ROOT}/test/ffi/run.py --compiler $<TARGET_FILE:c-->
        --cc ${CMINUS_FFI_CC})
    set_tests_properties(ffi_native PROPERTIES TIMEOUT 180 LABELS "ffi;e2e" DEPENDS c--)

    find_program(CMINUS_OPENSSL openssl)
    if(CMINUS_OPENSSL)
        add_test(NAME package_hub_signature COMMAND ${Python3_EXECUTABLE}
            ${CMINUS_ROOT}/test/package_hub_signature.py --compiler $<TARGET_FILE:c-->
            --openssl ${CMINUS_OPENSSL})
        set_tests_properties(package_hub_signature PROPERTIES
            TIMEOUT 120 LABELS "build;package" DEPENDS c--)
    endif()
    add_test(NAME release_archive COMMAND ${Python3_EXECUTABLE}
        ${CMINUS_ROOT}/test/release_archive.py
        --script ${CMINUS_ROOT}/scripts/make-release.py)
    set_tests_properties(release_archive PROPERTIES
        TIMEOUT 120 LABELS "build;release")
    add_test(NAME json_depth_limit COMMAND ${Python3_EXECUTABLE}
        ${CMINUS_ROOT}/test/json_depth_test.py --compiler $<TARGET_FILE:c-->)
    set_tests_properties(json_depth_limit PROPERTIES
        TIMEOUT 60 LABELS "build;frontend" DEPENDS c--)
    add_test(NAME eh_frame_unwind COMMAND ${Python3_EXECUTABLE}
        ${CMINUS_ROOT}/test/eh_frame/run.py --compiler $<TARGET_FILE:c-->)
    set_tests_properties(eh_frame_unwind PROPERTIES
        TIMEOUT 180 LABELS "backend;eh_frame;e2e" DEPENDS c--)
endif()
add_custom_target(check COMMAND ${CMAKE_CTEST_COMMAND} --output-on-failure
    DEPENDS c-- cminus_rt_fault runtime_test runtime_cases ${CMINUS_EXTRA_CHECK_DEPS})

# ---- e2e ----
function(cminus_add_e2e_test e2e_file)
    get_filename_component(_name "${e2e_file}" NAME_WE)
    set(_variants default single)
    if(_name STREQUAL "field_alias")
        list(APPEND _variants deep poll always)
    endif()
    if(_name STREQUAL "async_gc_deep")
        list(APPEND _variants two)
    endif()
    foreach(_variant IN LISTS _variants)
        set(_test e2e_${_name})
        if(_variant STREQUAL "single")
            set(_test e2e_${_name}_1proc)
        elseif(_variant STREQUAL "two")
            set(_test e2e_${_name}_2proc)
        endif()
        set(_extra "")
        if(CMINUS_E2E_EXTRA_ARGS)
            set(_extra "${CMINUS_E2E_EXTRA_ARGS}")
        endif()
        if(_variant MATCHES "^(deep|poll|always)$")
            string(APPEND _test "_${_variant}")
            if(_variant STREQUAL "deep")
                string(APPEND _extra " --deep-optimize")
            else()
                string(APPEND _extra " --safepoints=${_variant}")
            endif()
        endif()
        add_test(NAME ${_test} COMMAND ${CMAKE_COMMAND}
            -DCMINUS_RUN_E2E=1
            -DCMINUS_COMPILER=$<TARGET_FILE:c-->
            -DCMINUS_SOURCE=${e2e_file}
            -DCMINUS_WORKDIR=${CMAKE_BINARY_DIR}/e2e/${_variant}/${_name}
            -DCMINUS_EXTRA_ARGS=${_extra}
            -P "${CMINUS_ROOT}/test/CMakeLists.txt")
        set_tests_properties(${_test} PROPERTIES TIMEOUT 90 LABELS "e2e" DEPENDS c--)
        if(_name MATCHES "^async_")
            # ARM64 CI 运行器上 async GC 用例的调度/回收开销明显高于本地；
            # 90 秒会把正常但较慢的运行误判为超时。
            set_tests_properties(${_test} PROPERTIES TIMEOUT 300)
            if(_name STREQUAL "async_gc_deep" AND NOT _variant STREQUAL "single")
                # 该用例会同时启动多个生成任务、GC 标记和监控线程；与其它
                # 重型 async 用例并行运行时，CI 的小规格 ARM64 机器会出现
                # 远超本机开销的 GC/调度竞争。串行运行它不减少用例内部的
                # 并发度，只避免 CTest 进程之间的过度订阅。
                set_tests_properties(${_test} PROPERTIES RUN_SERIAL TRUE)
            endif()
        endif()
        if(_variant STREQUAL "two")
            # Regression coverage for the 2-worker P/GC race in async_gc_deep.
            set_tests_properties(${_test} PROPERTIES ENVIRONMENT "CMINUS_WORKERS=2")
        endif()
        if(_variant STREQUAL "single")
            set_tests_properties(${_test} PROPERTIES
                ENVIRONMENT "CMINUS_WORKERS=1;CMINUS_GC_GROWTH=0")
            if(WIN32 AND (_name STREQUAL "atomic_var" OR _name STREQUAL "atomic_concurrent"))
                # Windows 上单 worker 的 atomic 用例在真正的挂起线程异步抢占下
                # 每秒都要经历多次原子等待/唤醒；该用例在本地 VM 约需 176 秒。
                # Windows CI 的慢机器上单次实测可接近 15 分钟，因此给足余量；
                # 不串行化，避免两个长用例相加把整轮回归拖到二十多分钟。
                set_tests_properties(${_test} PROPERTIES TIMEOUT 1800)
            endif()
        endif()
        # 在 CTest 强杀之前给运行时 watchdog 留出时间输出快照并落 core/dump。
        # 普通 e2e 90s→60s，async 300s→270s，atomic 1800s→1770s。
        get_test_property(${_test} TIMEOUT _timeout)
        if(NOT _timeout)
            set(_timeout 90)
        endif()
        math(EXPR _watchdog_ms "(${_timeout} - 30) * 1000")
        if(_watchdog_ms LESS 10000)
            set(_watchdog_ms 10000)
        endif()
        cminus_add_watchdog_env(${_test} ${_watchdog_ms})
    endforeach()
endfunction()

file(GLOB CMINUS_E2E_SOURCES CONFIGURE_DEPENDS "${CMINUS_ROOT}/test/e2e/*.c--")
list(SORT CMINUS_E2E_SOURCES)
# 这几项直接验证真正异步抢占本身（默认循环无安全点、GC 只能靠异步停靠交帧）。
# Windows x86-64 通过 SuspendThread/上下文注入，POSIX x86-64 和 AArch64 Linux 通过信号；
# AArch64 POSIX 和 Windows ARM64 也已接入；其它未接入的目标不能加入默认套件。
if((NOT WIN32 AND CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64|amd64)$") OR
   (WIN32 AND CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64|amd64|aarch64|ARM64|arm64)$") OR
   ((CMAKE_SYSTEM_NAME STREQUAL "Linux" OR CMAKE_SYSTEM_NAME STREQUAL "Darwin") AND CMAKE_SYSTEM_PROCESSOR MATCHES "^(aarch64|arm64)$"))
    set(CMINUS_ASYNC_PREEMPT_TESTS 1)
else()
    set(CMINUS_ASYNC_PREEMPT_TESTS 0)
endif()
foreach(_src ${CMINUS_E2E_SOURCES})
    get_filename_component(_e2e_name "${_src}" NAME_WE)
    if((_e2e_name STREQUAL "async_preempt_loop" OR _e2e_name STREQUAL "async_gc_loop"
       OR _e2e_name STREQUAL "async_gc_deep")
       AND NOT CMINUS_ASYNC_PREEMPT_TESTS)
        continue()
    endif()
    cminus_add_e2e_test("${_src}")
endforeach()

if(EXISTS "${CMINUS_ROOT}/test/project_root/app/project_root.c--")
    cminus_add_e2e_test("${CMINUS_ROOT}/test/project_root/app/project_root.c--")
endif()

# 弱引用/终结器/var 全局根用例覆盖编译器生成的屏障路径；常规回归也开调试校验。
if(TEST e2e_gc_weak_finalizer)
    set_tests_properties(e2e_gc_weak_finalizer
                         PROPERTIES ENVIRONMENT "CMINUS_GC_VERIFY=1")
    set_tests_properties(e2e_gc_weak_finalizer_1proc
                         PROPERTIES ENVIRONMENT "CMINUS_WORKERS=1;CMINUS_GC_GROWTH=0;CMINUS_GC_VERIFY=1")
endif()

# ---- deep-optimize：内联 + 旋转惯用法 → ror/rol（macOS x86-64）----
if(APPLE AND CMAKE_SYSTEM_PROCESSOR MATCHES "x86_64|amd64")
    add_test(NAME deep_bit_idiom_ror_rol COMMAND ${CMAKE_COMMAND}
        -DCMINUS_RUN_DEEP_IDIOM=1
        -DCMINUS_COMPILER=$<TARGET_FILE:c-->
        -DCMINUS_SOURCE=${CMINUS_ROOT}/test/e2e/deep_bit_idiom.c--
        -DCMINUS_WORKDIR=${CMAKE_BINARY_DIR}/deep/bit_idiom
        -P "${CMINUS_ROOT}/test/CMakeLists.txt")
    set_tests_properties(deep_bit_idiom_ror_rol PROPERTIES
        TIMEOUT 90 LABELS "deep;e2e" DEPENDS c--)
    add_test(NAME default_codegen_shape COMMAND ${CMAKE_COMMAND}
        -DCMINUS_RUN_DEFAULT_CODEGEN=1
        -DCMINUS_COMPILER=$<TARGET_FILE:c-->
        -DCMINUS_SOURCE=${CMINUS_ROOT}/test/e2e/opt_codegen.c--
        -DCMINUS_WORKDIR=${CMAKE_BINARY_DIR}/default/codegen
        -P "${CMINUS_ROOT}/test/CMakeLists.txt")
    set_tests_properties(default_codegen_shape PROPERTIES
        TIMEOUT 90 LABELS "e2e" DEPENDS c--)
endif()

# ---- 前端源码用例：test/*.c--（--check）；名字含 _err_ 期望失败 ----
function(cminus_add_source_test test_file)
    get_filename_component(_name "${test_file}" NAME_WE)
    set(_fail 0)
    if(_name MATCHES "_err_")
        set(_fail 1)
    endif()
    add_test(NAME src_${_name} COMMAND ${CMAKE_COMMAND}
        -DCMINUS_RUN_ONE=1
        -DCMINUS_COMPILER=$<TARGET_FILE:c-->
        -DCMINUS_SOURCE=${test_file}
        -DCMINUS_EXTRA_ARGS=--check
        -DCMINUS_EXPECT_FAIL=${_fail}
        -P "${CMINUS_ROOT}/test/CMakeLists.txt")
    set_tests_properties(src_${_name} PROPERTIES TIMEOUT 30 LABELS "frontend" DEPENDS c--)
endfunction()

file(GLOB CMINUS_TEST_SOURCES CONFIGURE_DEPENDS "${CMINUS_ROOT}/test/*.c--")
list(SORT CMINUS_TEST_SOURCES)
foreach(_src ${CMINUS_TEST_SOURCES})
    cminus_add_source_test("${_src}")
endforeach()

# ---- CLI 诊断 ----
if(EXISTS "${CMINUS_ROOT}/test/cli_expect.cmake")
    set(_cli_cases
        "cli_bad_safepoints|--safepoints=invalid|仅支持 poll、always 或 off|-"
        "cli_android_needs_arch|--platform=android|必须指定 --arch|-"
        "cli_desktop_rejects_app|--type=app|只用于 android、ios 和 ios-simulator|-"
        "cli_apk_unknown|--type=apk|未知的构建类型|-"
        "cli_ipa_unknown|--type=ipa|未知的构建类型|-"
        "cli_ios_rejects_cli|--platform=ios~--arch=arm64|没有命令行程序|-"
        "cli_arch_all_needs_app|--platform=android~--arch=all|只用于 Android 应用包|-"
        "cli_reserved_platform_ipados|--platform=ipados|尚未实现|-"
        "cli_reserved_arch_riscv64|--arch=riscv64|尚未实现|-"
        "cli_reserved_type_desktop|--type=desktop|尚未实现|-"
        "cli_reserved_type_web|--type=web|尚未实现|-"
        "cli_unknown_type_value|--type=exe|未知的构建类型|-"
        "cli_check_rejects_obj|--check~--type=obj|不能同时使用|-"
        "cli_link_rejects_obj|--type=obj~--link=x.o|--link 只用于|-"
        "cli_emit_ir_rejects_check|--emit-ir~--check|--emit-ir 不能与|-"
        "cli_package_flag_removed|--package=org.example.hello|config.json 的 package|-"
        "cli_identity_flag_removed|--identity=Apple Development|config.json 的 package|-"
        "cli_keystore_flag_removed|--keystore=release.keystore|config.json 的 package|-")
    foreach(_case IN LISTS _cli_cases)
        string(REPLACE "|" ";" _parts "${_case}")
        list(GET _parts 0 _name)
        list(GET _parts 1 _opt)
        list(GET _parts 2 _expect)
        list(GET _parts 3 _dir)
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
        set_tests_properties(${_name} PROPERTIES TIMEOUT 30 LABELS "cli" DEPENDS c--)
    endforeach()

    add_test(NAME cli_require_explicit_std_import COMMAND ${CMAKE_COMMAND}
        -DCMINUS_COMPILER=$<TARGET_FILE:c-->
        -DCMINUS_CLI_OPT=--check
        "-DCMINUS_CLI_EXPECT=未找到方法 contains"
        -DCMINUS_CLI_SOURCE=${CMINUS_ROOT}/test/modules/imp_no_transitive.c--
        -P "${CMINUS_ROOT}/test/cli_expect.cmake")
    set_tests_properties(cli_require_explicit_std_import PROPERTIES TIMEOUT 30 LABELS "cli" DEPENDS c--)
    add_test(NAME cli_import_alias_missing_member COMMAND ${CMAKE_COMMAND}
        -DCMINUS_COMPILER=$<TARGET_FILE:c-->
        -DCMINUS_CLI_OPT=--check
        "-DCMINUS_CLI_EXPECT=模块 m 没有成员 nothing"
        -DCMINUS_CLI_SOURCE=${CMINUS_ROOT}/test/types_err_import_module_alias_missing.c--
        -P "${CMINUS_ROOT}/test/cli_expect.cmake")
    set_tests_properties(cli_import_alias_missing_member PROPERTIES TIMEOUT 30 LABELS "cli" DEPENDS c--)

    add_test(NAME cli_time_phases COMMAND ${CMAKE_COMMAND}
        -DCMINUS_COMPILER=$<TARGET_FILE:c-->
        "-DCMINUS_SOURCE=${CMINUS_ROOT}/test/e2e/boundary.c--"
        "-DCMINUS_OUTPUT=${CMAKE_CURRENT_BINARY_DIR}/cli_time_phases.o"
        -P "${CMINUS_ROOT}/test/phase_timing_expect.cmake")
    set_tests_properties(cli_time_phases PROPERTIES TIMEOUT 120 LABELS "cli" DEPENDS c--)

    if(EXISTS "${CMINUS_ROOT}/test/lexer_err_column_cjk.c--")
        add_test(NAME diag_column_codepoint COMMAND ${CMAKE_COMMAND}
            -DCMINUS_COMPILER=$<TARGET_FILE:c-->
            -DCMINUS_CLI_OPT=--check
            -DCMINUS_CLI_EXPECT=[2:10]
            -DCMINUS_CLI_SOURCE=${CMINUS_ROOT}/test/lexer_err_column_cjk.c--
            -P "${CMINUS_ROOT}/test/cli_expect.cmake")
        set_tests_properties(diag_column_codepoint PROPERTIES TIMEOUT 30 LABELS "cli")
    endif()
    if(EXISTS "${CMINUS_ROOT}/test/lexer_err_column_comment_cjk.c--")
        add_test(NAME diag_column_comment_codepoint COMMAND ${CMAKE_COMMAND}
            -DCMINUS_COMPILER=$<TARGET_FILE:c-->
            -DCMINUS_CLI_OPT=--check
            -DCMINUS_CLI_EXPECT=[1:23]
            -DCMINUS_CLI_SOURCE=${CMINUS_ROOT}/test/lexer_err_column_comment_cjk.c--
            -P "${CMINUS_ROOT}/test/cli_expect.cmake")
        set_tests_properties(diag_column_comment_codepoint PROPERTIES TIMEOUT 30 LABELS "cli")
    endif()
endif()

# ---- 项目 build ----
if(EXISTS "${CMINUS_ROOT}/test/project_build")
    add_test(NAME build_project COMMAND ${CMAKE_COMMAND}
        -DCMINUS_RUN_BUILD=1
        -DCMINUS_COMPILER=$<TARGET_FILE:c-->
        -DCMINUS_PROJECT=${CMINUS_ROOT}/test/project_build
        -DCMINUS_WORKDIR=${CMAKE_BINARY_DIR}/build_project
        -P "${CMINUS_ROOT}/test/CMakeLists.txt")
    set_tests_properties(build_project PROPERTIES TIMEOUT 120 LABELS "build")

    add_test(NAME build_direct COMMAND ${CMAKE_COMMAND}
        -DCMINUS_RUN_DIRECT=1
        -DCMINUS_COMPILER=$<TARGET_FILE:c-->
        -DCMINUS_PROJECT=${CMINUS_ROOT}/test/project_build
        -DCMINUS_WORKDIR=${CMAKE_BINARY_DIR}/build_direct
        -P "${CMINUS_ROOT}/test/CMakeLists.txt")
    set_tests_properties(build_direct PROPERTIES TIMEOUT 120 LABELS "build")
endif()

message(STATUS "C-- 测试：e2e=${CMINUS_E2E_SOURCES} 已注册；原生产物需要 --type=cli（e2e 已自动附加）")
