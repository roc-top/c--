# 用 LLVM 工具链校验生成的 .ll。
#
# 用法（CMake -P 脚本）：
#   cmake -DIR_SMOKE=<exe> -DVALIDATOR=<llvm-as|opt|clang> [-DVIA_OPT=1|-DVIA_CLANG=1] -DOUT=<file> -P run_validator.cmake
#
# 校验逻辑：
#   1. 跑 ir_smoke，把 IR 写到 OUT
#   2. 用 VALIDATOR 检查（llvm-as / opt -passes=verify / clang -x ir -c）
execute_process(
    COMMAND "${IR_SMOKE}" "${OUT}"
    RESULT_VARIABLE run_rc
    OUTPUT_VARIABLE run_out
    ERROR_VARIABLE run_err)
if(NOT run_rc EQUAL 0)
    message(FATAL_ERROR "ir_smoke 运行失败 (${run_rc}):\n${run_out}\n${run_err}")
endif()

if(VIA_OPT)
    execute_process(
        COMMAND "${VALIDATOR}" -passes=verify -disable-output "${OUT}"
        RESULT_VARIABLE check_rc
        OUTPUT_VARIABLE check_out
        ERROR_VARIABLE check_err)
elseif(VIA_CLANG)
    # clang 没有独立的 verifier 驱动；用 -c 走完整的解析 + verifier。
    # 注意 -fsyntax-only 对 IR 输入不生效（不解析），不能用。
    set(out_obj "${OUT}.o")
    execute_process(
        COMMAND "${VALIDATOR}" -x ir -c "${OUT}" -o "${out_obj}"
        RESULT_VARIABLE check_rc
        OUTPUT_VARIABLE check_out
        ERROR_VARIABLE check_err)
    file(REMOVE "${out_obj}")
else()
    # llvm-as 解析 + verifier，不产出目标文件。
    execute_process(
        COMMAND "${VALIDATOR}" "${OUT}" -o /dev/null
        RESULT_VARIABLE check_rc
        OUTPUT_VARIABLE check_out
        ERROR_VARIABLE check_err)
endif()

# target triple 被覆盖的警告不算错误。
string(REPLACE "overriding the module target triple" "" filtered "${check_err}")

if(NOT check_rc EQUAL 0)
    message(FATAL_ERROR "LLVM 校验失败 (${check_rc}):\n${filtered}")
endif()

file(READ "${OUT}" text)
string(LENGTH "${text}" len)
message(STATUS "IR 校验通过：${VALIDATOR} 接受了 ${len} 字节的 IR")
