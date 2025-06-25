cmake_minimum_required(VERSION 3.29)
project(c--)

set(CMAKE_CXX_STANDARD 14)

aux_source_directory(src/lexer LEXER_SRCS)
aux_source_directory(src/parse PARSE_SRCS)
aux_source_directory(src/exception EXCEPTION_SRCS)


# 主项目可执行目标（c--）
add_executable(
    ${CMAKE_PROJECT_NAME}
    src/main.cpp

    ${LEXER_SRCS}
    ${PARSE_SRCS}
    ${EXCEPTION_SRCS}
)

