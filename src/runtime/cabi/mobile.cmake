# 为本机编译器准备 Android / iOS 运行时静态库。
# 产物放在 <编译器所在目录>/rt/<目标>/libcminus_rt.a。
# 找不到 NDK 或 Xcode SDK 时跳过，不挡住桌面编译器。

include(ExternalProject)

option(CMINUS_MOBILE_RT "为本机编译器准备 Android/iOS 运行时静态库（需要 NDK/Xcode）" ON)

function(cminus_add_mobile_rt name)
    cmake_parse_arguments(RT "" "DEST" "CMAKE_ARGS" ${ARGN})
    set(build_dir "${CMAKE_BINARY_DIR}/rt-build/${name}")
    set(dest "${CMAKE_BINARY_DIR}/rt/${RT_DEST}/libcminus_rt.a")
    ExternalProject_Add(${name}
        SOURCE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/src/runtime/cabi"
        BINARY_DIR "${build_dir}"
        CMAKE_ARGS
            -DCMINUS_RT_ROOT=${CMAKE_CURRENT_SOURCE_DIR}
            -DCMAKE_BUILD_TYPE=Release
            -DCMAKE_TRY_COMPILE_TARGET_TYPE=STATIC_LIBRARY
            ${RT_CMAKE_ARGS}
        BUILD_BYPRODUCTS "${build_dir}/libcminus_rt.a"
        INSTALL_COMMAND ${CMAKE_COMMAND} -E make_directory "${CMAKE_BINARY_DIR}/rt/${RT_DEST}"
        COMMAND ${CMAKE_COMMAND} -E copy "${build_dir}/libcminus_rt.a" "${dest}"
        BUILD_ALWAYS OFF
    )
    add_dependencies(${CMAKE_PROJECT_NAME} ${name})
endfunction()

if(NOT CMINUS_MOBILE_RT)
    message(STATUS "CMINUS_MOBILE_RT=OFF：跳过 Android/iOS 运行时")
    return()
endif()

set(CMINUS_NDK "")
if(DEFINED ENV{ANDROID_NDK_HOME} AND IS_DIRECTORY "$ENV{ANDROID_NDK_HOME}")
    set(CMINUS_NDK "$ENV{ANDROID_NDK_HOME}")
elseif(DEFINED ENV{ANDROID_NDK_ROOT} AND IS_DIRECTORY "$ENV{ANDROID_NDK_ROOT}")
    set(CMINUS_NDK "$ENV{ANDROID_NDK_ROOT}")
else()
    set(_ndk_roots "")
    if(DEFINED ENV{ANDROID_HOME})
        list(APPEND _ndk_roots "$ENV{ANDROID_HOME}/ndk")
    endif()
    if(DEFINED ENV{HOME})
        list(APPEND _ndk_roots "$ENV{HOME}/Library/Android/sdk/ndk" "$ENV{HOME}/Android/Sdk/ndk")
    endif()
    set(_ndk_versions "")
    foreach(_root IN LISTS _ndk_roots)
        if(IS_DIRECTORY "${_root}")
            file(GLOB _found LIST_DIRECTORIES true "${_root}/*")
            list(APPEND _ndk_versions ${_found})
        endif()
    endforeach()
    if(_ndk_versions)
        list(SORT _ndk_versions)
        list(GET _ndk_versions -1 CMINUS_NDK)
    endif()
endif()

if(CMINUS_NDK AND EXISTS "${CMINUS_NDK}/build/cmake/android.toolchain.cmake")
    message(STATUS "Android NDK: ${CMINUS_NDK}")
    foreach(_pair "android-arm64|arm64-v8a" "android-x86_64|x86_64")
        string(REPLACE "|" ";" _bits "${_pair}")
        list(GET _bits 0 _dest)
        list(GET _bits 1 _abi)
        string(REPLACE "-" "_" _rt_name "cminus_rt_${_dest}")
        cminus_add_mobile_rt(${_rt_name}
            DEST ${_dest}
            CMAKE_ARGS
                -DCMAKE_TOOLCHAIN_FILE=${CMINUS_NDK}/build/cmake/android.toolchain.cmake
                -DANDROID_ABI=${_abi}
                -DANDROID_PLATFORM=android-24
                -DANDROID_STL=c++_static
        )
    endforeach()
else()
    message(STATUS "未找到 Android NDK，跳过 Android 运行时。设置 ANDROID_NDK_HOME 后重新配置。")
endif()

if(APPLE)
    message(STATUS "将构建 iOS / iOS 模拟器运行时")
    cminus_add_mobile_rt(cminus_rt_ios_arm64
        DEST ios-arm64
        CMAKE_ARGS
            -DCMINUS_RT_IOS_MAIN=ON
            -DCMAKE_SYSTEM_NAME=iOS
            -DCMAKE_OSX_ARCHITECTURES=arm64
            -DCMAKE_OSX_SYSROOT=iphoneos
            -DCMAKE_OSX_DEPLOYMENT_TARGET=15.0
    )
    foreach(_arch arm64 x86_64)
        cminus_add_mobile_rt(cminus_rt_ios_simulator_${_arch}
            DEST ios-simulator-${_arch}
            CMAKE_ARGS
                -DCMINUS_RT_IOS_MAIN=ON
                -DCMAKE_SYSTEM_NAME=iOS
                -DCMAKE_OSX_ARCHITECTURES=${_arch}
                -DCMAKE_OSX_SYSROOT=iphonesimulator
                -DCMAKE_OSX_DEPLOYMENT_TARGET=15.0
        )
    endforeach()
endif()
