# 命令行与配置的期望失败用例：编译器必须以非零退出码失败，且输出包含指定文本。
# 参数：
#   CMINUS_COMPILER    编译器路径
#   CMINUS_CLI_OPT     传给编译器的参数，多个参数用 ~ 分隔，如 build~--check
#   CMINUS_CLI_EXPECT  输出中必须包含的文本
#   CMINUS_CLI_SOURCE  可选，追加在参数末尾的源文件
#   CMINUS_CLI_DIR     可选，工作目录（用于 c-- build 的配置用例）
# 用法：cmake -DCMINUS_COMPILER=... -DCMINUS_CLI_OPT=--deep-optimize -DCMINUS_CLI_EXPECT=尚未实现
#        -DCMINUS_CLI_SOURCE=... -P test/cli_expect.cmake
if(NOT CMINUS_COMPILER OR NOT CMINUS_CLI_OPT OR NOT CMINUS_CLI_EXPECT)
    message(FATAL_ERROR "cli_expect.cmake 参数不完整")
endif()
string(REPLACE "~" ";" _opts "${CMINUS_CLI_OPT}")
set(_cmd "${CMINUS_COMPILER}" ${_opts})
if(CMINUS_CLI_SOURCE)
    list(APPEND _cmd "${CMINUS_CLI_SOURCE}")
endif()
set(_run_opts)
if(CMINUS_CLI_DIR)
    set(_run_opts WORKING_DIRECTORY "${CMINUS_CLI_DIR}")
endif()
# Windows 上默认按本机 ACP 解码管道，会把编译器 UTF-8 中文报错读成乱码；
# 显式 UTF-8，与源码字面量和 macOS/Linux 管道语义对齐。
execute_process(COMMAND ${_cmd}
    ${_run_opts}
    RESULT_VARIABLE _rv OUTPUT_VARIABLE _out ERROR_VARIABLE _err
    ENCODING UTF-8)
set(_all "${_out}${_err}")
if(_rv EQUAL 0)
    message(FATAL_ERROR "期望失败但成功: ${CMINUS_CLI_OPT}")
endif()
string(FIND "${_all}" "${CMINUS_CLI_EXPECT}" _pos)
if(_pos EQUAL -1)
    message(FATAL_ERROR "${CMINUS_CLI_OPT} 的输出缺少“${CMINUS_CLI_EXPECT}”:\n${_all}")
endif()
