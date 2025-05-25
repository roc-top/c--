cmake_minimum_required(VERSION 3.29)
project(c--)

set(CMAKE_CXX_STANDARD 14)

aux_source_directory(src/lexer LEXER_SRCS)
add_library(lexer_lib STATIC ${LEXER_SRCS})  # 关键改动：将 lexer 编译为库

# 主项目可执行目标（c--）
add_executable(${CMAKE_PROJECT_NAME}
    src/main.cpp
)
target_link_libraries(${CMAKE_PROJECT_NAME} PRIVATE lexer_lib)  # 链接 lexer 库
