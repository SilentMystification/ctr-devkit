# SPDX-License-Identifier: MIT
# Copyright (c) the ctr-devkit authors
#
# core3test: standalone test CIA for ARM11 core 3 and the MPCore watchdog
# (docs/CORE3_TESTS.md). Contains no game assets. Build it like the supervisor
# (cmake -S core3test -B build/core3test with the 3DS toolchain file).
# Gives core3test.3dsx and core3test.cia (title 000400000FD88D00).

cmake_minimum_required(VERSION 3.20)
project(ctrdk_core3test C ASM)

if(NOT TARGET ctrdk_crash)
    add_subdirectory("${CMAKE_CURRENT_LIST_DIR}/.." ctr-devkit)
endif()

add_executable(core3test main.c)
target_compile_options(core3test PRIVATE $<$<COMPILE_LANGUAGE:C>:-O2 -g -Wall -Wextra -Werror -Wno-unused-parameter>)
target_link_libraries(core3test PRIVATE ctru m)
ctrdk_build_stamp(core3test)

ctrdk_add_app(core3test
    TITLE "ctr-devkit core3test"
    DESCRIPTION "ARM11 core 3 and MPCore watchdog tests"
    UNIQUE_ID 0xFD88D
    PRODUCT_CODE CTR-N-CDKC
    RSF "${CMAKE_CURRENT_LIST_DIR}/core3test.rsf"
    ICON "${CMAKE_CURRENT_LIST_DIR}/icon.png"
    BANNER "${CMAKE_CURRENT_LIST_DIR}/banner.png")
