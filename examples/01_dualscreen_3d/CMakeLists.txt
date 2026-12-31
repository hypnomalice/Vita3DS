# SPDX-License-Identifier: MIT
cmake_minimum_required(VERSION 3.16)

if(DEFINED ENV{VITASDK} AND NOT DEFINED CMAKE_TOOLCHAIN_FILE)
    set(CMAKE_TOOLCHAIN_FILE "$ENV{VITASDK}/share/vita.toolchain.cmake" CACHE PATH "VitaSDK toolchain file")
endif()

project(Vita3DS_01_DualScreen3D LANGUAGES C CXX)

include("$ENV{VITASDK}/share/vita.cmake" REQUIRED)

find_package(Python3 COMPONENTS Interpreter REQUIRED)
find_package(VitaGXM REQUIRED)
find_package(VitaPICA REQUIRED)
find_package(Vita3DS REQUIRED)

set(V3DS_DEMO_3DSX   "${CMAKE_CURRENT_BINARY_DIR}/guest_demo.3dsx")
set(V3DS_DEMO_3DSX_H "${CMAKE_CURRENT_BINARY_DIR}/guest_3dsx_data.h")
set(V3DS_GEN_DIR     "${CMAKE_CURRENT_BINARY_DIR}/guest_gen")

add_custom_command(
    OUTPUT "${V3DS_DEMO_3DSX}" "${V3DS_DEMO_3DSX_H}"
    COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/build_guest_3dsx.py"
            -o "${V3DS_DEMO_3DSX}" --c-header "${V3DS_DEMO_3DSX_H}"
    DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/build_guest_3dsx.py"
    COMMENT "Assembling clean-room ARMv6K+VFPv2 guest_demo.3dsx"
)

add_custom_command(
    OUTPUT "${V3DS_GEN_DIR}/gen_meta.h" "${V3DS_GEN_DIR}/gen_00.cpp" "${V3DS_GEN_DIR}/gen_table.cpp"
    COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/../../tools/v3ds_recomp.py"
            "${V3DS_DEMO_3DSX}" -o "${V3DS_GEN_DIR}" --chunks 1
    DEPENDS "${V3DS_DEMO_3DSX}" "${CMAKE_CURRENT_SOURCE_DIR}/../../tools/v3ds_recomp.py"
    COMMENT "Statically recompiling guest_demo.3dsx -> C++"
)

add_executable(Vita3DS_01_DualScreen3D
    main_vita.cpp
    "${V3DS_GEN_DIR}/gen_00.cpp"
    "${V3DS_GEN_DIR}/gen_table.cpp"
    "${V3DS_DEMO_3DSX_H}"
)

target_include_directories(Vita3DS_01_DualScreen3D PRIVATE
    "${V3DS_GEN_DIR}"
    "${CMAKE_CURRENT_BINARY_DIR}"
)

target_compile_options(Vita3DS_01_DualScreen3D PRIVATE
    -O2 -Wall -Wextra -Wno-unused-parameter -Wno-unused-label
    -ffunction-sections -fdata-sections
    -mcpu=cortex-a9 -mtune=cortex-a9 -mfpu=neon
)
target_link_options(Vita3DS_01_DualScreen3D PRIVATE -Wl,--gc-sections)

target_link_libraries(Vita3DS_01_DualScreen3D PRIVATE
    Vita3DS::Vita3DS
    VitaPICA::VitaPICA
    VitaGXM::VitaGXM
    SceCtrl_stub
    SceTouch_stub
    ScePower_stub
    SceAppUtil_stub
    SceDisplay_stub
    SceGxm_stub
    SceSysmem_stub
    SceKernelThreadMgr_stub
    SceIofilemgr_stub
    SceRtc_stub
    SceAudio_stub
    m
)

vita_create_self(Vita3DS_01_DualScreen3D.self Vita3DS_01_DualScreen3D)
vita_create_vpk(Vita3DS_01_DualScreen3D.vpk V3DS00001 Vita3DS_01_DualScreen3D.self
    VERSION 01.00
    NAME "Vita3DS DualScreen"
)
