# --time-phases 成功路径检查：报告必须写到 stderr，并包含后端各阶段。
if(NOT CMINUS_COMPILER OR NOT CMINUS_SOURCE OR NOT CMINUS_OUTPUT)
    message(FATAL_ERROR "phase_timing_expect.cmake 参数不完整")
endif()
execute_process(
    COMMAND "${CMINUS_COMPILER}" --time-phases --type=obj --no-debug-info
        "${CMINUS_SOURCE}" -o "${CMINUS_OUTPUT}"
    RESULT_VARIABLE _rv OUTPUT_VARIABLE _out ERROR_VARIABLE _err ENCODING UTF-8)
if(NOT _rv EQUAL 0)
    message(FATAL_ERROR "--time-phases 编译失败 (${_rv}):\n${_err}")
endif()
foreach(_phase
        mid-end ir-translate machine-passes register-allocation
        instruction-selection mc-encoding object-write)
    string(FIND "${_err}" "\n  ${_phase} " _pos)
    if(_pos EQUAL -1)
        message(FATAL_ERROR "--time-phases 缺少阶段 ${_phase}:\n${_err}")
    endif()
endforeach()
string(FIND "${_out}" "c-- phase timing" _stdout_pos)
if(NOT _stdout_pos EQUAL -1)
    message(FATAL_ERROR "--time-phases 不应污染 stdout")
endif()
