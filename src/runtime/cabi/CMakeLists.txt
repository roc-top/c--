cmake_minimum_required(VERSION 3.16)
project(cminus_rt_cross LANGUAGES CXX)

if(NOT CMINUS_RT_ROOT)
    message(FATAL_ERROR "交叉编译运行时需要 -DCMINUS_RT_ROOT=<仓库根>")
endif()

set(CMAKE_CXX_STANDARD 14)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

if(CMINUS_RT_IOS_MAIN)
    enable_language(OBJCXX)
endif()

include("${CMAKE_CURRENT_LIST_DIR}/cabi.cmake")
cminus_add_rt_library("${CMINUS_RT_ROOT}")
