# atcid 微实现 —— 构建脚本
#
# CLion：直接 Open 这个目录（会识别 CMakeLists.txt），选 MinGW 工具链，点 Run
# VS    ：文件 → 打开 → CMake，选这个目录，同样能编
# 命令行：cmake -B build && cmake --build build
#
cmake_minimum_required(VERSION 3.15)
project(atcid_micro C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)

add_executable(atcid_micro atcid_micro.c)

if(WIN32)
    # Winsock（socket / select / recv / send）
    target_link_libraries(atcid_micro ws2_32)
    if(MSVC)
        target_compile_options(atcid_micro PRIVATE /utf-8 /W3)
    else()
        target_compile_options(atcid_micro PRIVATE -Wall)
    endif()
else()
    # Linux / Android：真正的 pthread
    find_package(Threads REQUIRED)
    target_link_libraries(atcid_micro Threads::Threads)
endif()
