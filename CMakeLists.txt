cmake_minimum_required(VERSION 3.22)
project(Jadeight2C C CXX)

# ---------------------------------------------------------------------------
# C11 虚拟机 + 宿主运行器 jadeightc
# ---------------------------------------------------------------------------
set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()

find_package(PkgConfig REQUIRED)
pkg_check_modules(LIBFFI REQUIRED libffi)
find_package(Threads REQUIRED)

# ISA 唯一事实源目录（只读引用，用于 isa_dump 的逐项对照）
set(JADEIGHT_VM_DIR ${CMAKE_CURRENT_SOURCE_DIR}/../Jadeight2ReWrite)

add_executable(jadeightc main.c vm.c selftest.c)
target_compile_options(jadeightc PRIVATE -std=c11 -O3 -Wall)
target_include_directories(jadeightc PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(jadeightc PRIVATE ${LIBFFI_LIBRARIES} Threads::Threads m dl)
# 标准库 .so 编译期默认路径：可用 -DJ8_STDLIB_LIB=/path/libj8std.so 覆盖
set(J8_STDLIB_LIB "" CACHE STRING "Path to libj8std.so (default: ../JadeightCompiler/build/libj8std.so)")
if(NOT J8_STDLIB_LIB)
  set(J8_STDLIB_LIB "${CMAKE_CURRENT_SOURCE_DIR}/../JadeightCompiler/build/libj8std.so")
endif()
target_compile_definitions(jadeightc PRIVATE J8_STDLIB_LIB="${J8_STDLIB_LIB}")

# ---------------------------------------------------------------------------
# ISA 漂移检查器（C++ 侧 include isa.hpp 取真值，与 isa_c.h 逐项对比）
# ---------------------------------------------------------------------------
add_executable(isa_dump tools/isa_dump.cpp)
target_compile_options(isa_dump PRIVATE -std=c++20 -O2 -Wall -Wno-unused-parameter)
target_include_directories(isa_dump PRIVATE ${JADEIGHT_VM_DIR} ${CMAKE_CURRENT_SOURCE_DIR})

add_custom_target(check_isa
    COMMAND ${CMAKE_COMMAND} -E env BUILD_DIR=${CMAKE_BINARY_DIR}
            ${CMAKE_CURRENT_SOURCE_DIR}/tools/check_isa.sh
    DEPENDS isa_dump
    COMMENT "ISA 对照：isa.hpp ↔ isa_c.h")

# ---------------------------------------------------------------------------
# 差分测试器：随机字节码 → C 版 vs C++ 版 j8run 逐字节对拍
# ---------------------------------------------------------------------------
add_executable(difftest tools/difftest.c)
target_compile_options(difftest PRIVATE -std=c11 -O3 -Wall)
target_include_directories(difftest PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})

add_custom_target(check_all
    COMMAND ${CMAKE_COMMAND} -E env BUILD_DIR=${CMAKE_BINARY_DIR}
            ${CMAKE_CURRENT_SOURCE_DIR}/tools/check_isa.sh
    COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/build/jadeightc --selftest
    COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/tools/run_regression.sh
    COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/tools/run_jasm_exceptions.sh
    COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/tools/run_lib_test.sh
    DEPENDS jadeightc isa_dump difftest
    COMMENT "ISA 对照 + 自测 + 全量回归 + 手写 .jasm 异常对拍 + --lib 路径")
