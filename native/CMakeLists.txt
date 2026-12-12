cmake_minimum_required(VERSION 3.25)
project(atrium_native VERSION 3.1.1 LANGUAGES CXX RC)
if(MSVC AND CMAKE_GENERATOR MATCHES "^Ninja")
    # Ninja 按字节识别 /showIncludes。控制台代码页与 cl 输出编码不同时，
    # CMake 自动转码会改变前缀，导致修改头文件后继续链接旧对象。
    set(probe_dir "${CMAKE_CURRENT_BINARY_DIR}/CMakeFiles/atrium-includes")
    file(MAKE_DIRECTORY "${probe_dir}")
    file(TOUCH "${probe_dir}/probe.cpp" "${probe_dir}/probe.h")
    execute_process(COMMAND "${CMAKE_CXX_COMPILER}" /nologo /showIncludes /c /FIprobe.h probe.cpp
        WORKING_DIRECTORY "${probe_dir}" OUTPUT_VARIABLE probe_output
        ENCODING NONE COMMAND_ERROR_IS_FATAL ANY)
    if(NOT probe_output MATCHES "\n([^\r\n]+: +)[A-Za-z]:[^\r\n]+probe\\.h")
        message(FATAL_ERROR "无法识别 MSVC 头文件依赖输出：${probe_output}")
    endif()
    set(CMAKE_CL_SHOWINCLUDES_PREFIX "${CMAKE_MATCH_1}")
    set(CMAKE_CXX_CL_SHOWINCLUDES_PREFIX "${CMAKE_MATCH_1}")
endif()
option(ATRIUM_DEVELOPMENT "Run without changing installed-app registration or Windows startup" ON)
option(ATRIUM_ASAN "Build with AddressSanitizer" OFF)
option(ATRIUM_BUILD_TESTS "Build native regression checks" OFF)
if(ATRIUM_BUILD_TESTS)
    enable_testing()
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
# Static CRT: the core starts even if no runtime is installed.
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
add_compile_options("$<$<COMPILE_LANGUAGE:CXX>:/utf-8;/DUNICODE;/D_UNICODE>")
set(atrium_strict_options "$<$<COMPILE_LANGUAGE:CXX>:/W4;/WX;/permissive->")
# Release keeps its symbols (a .pdb beside the .exe, not shipped), so a hang or a crash can be
# read; the optimisations are the same.
add_compile_options("$<$<AND:$<COMPILE_LANGUAGE:CXX>,$<CONFIG:Release>>:/Zi>")
if(ATRIUM_ASAN)
    add_compile_options("$<$<COMPILE_LANGUAGE:CXX>:/fsanitize=address>")
    add_link_options("$<$<CONFIG:Release>:/DEBUG;/INCREMENTAL:NO;/OPT:NOICF>")
else()
    add_link_options("$<$<CONFIG:Release>:/DEBUG;/OPT:REF;/OPT:ICF>")
endif()

add_subdirectory(core)
add_subdirectory(finder)

if(ATRIUM_BUILD_TESTS)
    add_subdirectory(tests)
endif()
