# SPDX-License-Identifier: MIT
cmake_minimum_required(VERSION 3.16)

option(VITA3DS_HOST_ONLY "Build host-only Vita3DS library and unit tests without VitaSDK" OFF)
option(VITA3DS_BUILD_TESTS "Build Vita3DS host unit tests" ON)

if(NOT VITA3DS_HOST_ONLY AND DEFINED ENV{VITASDK} AND NOT DEFINED CMAKE_TOOLCHAIN_FILE)
    set(CMAKE_TOOLCHAIN_FILE "$ENV{VITASDK}/share/vita.toolchain.cmake" CACHE PATH "VitaSDK toolchain file")
endif()

project(Vita3DS VERSION 1.0.0 LANGUAGES C CXX)

if(NOT VITA3DS_HOST_ONLY AND NOT VITA)
    message(FATAL_ERROR "Vita3DS requires the PS Vita (VitaSDK) toolchain (or pass -DVITA3DS_HOST_ONLY=ON for host tests)")
endif()

set(VITA3DS_VITAPICA_DIR "" CACHE PATH "Optional path to local VitaPICA source checkout")

if(NOT TARGET VitaPICA::VitaPICA)
    if(VITA3DS_VITAPICA_DIR)
        if(VITA3DS_HOST_ONLY)
            set(VITAPICA_HOST_ONLY ON CACHE BOOL "" FORCE)
            set(VITAPICA_BUILD_TESTS OFF CACHE BOOL "" FORCE)
        endif()
        add_subdirectory("${VITA3DS_VITAPICA_DIR}" "${CMAKE_CURRENT_BINARY_DIR}/_vitapica" EXCLUDE_FROM_ALL)
    else()
        find_package(VitaPICA REQUIRED)
    endif()
endif()

add_library(Vita3DS STATIC
    src/v3ds_mem.c
    src/v3ds_loader.c
    src/v3ds_kernel.c
    src/v3ds_fs.c
    src/v3ds_dsp.c
    src/v3ds_y2r.c
    src/v3ds_services.c
)
add_library(Vita3DS::Vita3DS ALIAS Vita3DS)

set_target_properties(Vita3DS PROPERTIES
    C_STANDARD 11
    C_STANDARD_REQUIRED ON
    C_EXTENSIONS OFF
    CXX_STANDARD 17
    CXX_STANDARD_REQUIRED ON
)

target_include_directories(Vita3DS
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<INSTALL_INTERFACE:include>
    PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src
)

if(VITA3DS_HOST_ONLY)
    target_compile_definitions(Vita3DS PUBLIC VITA3DS_HOST_ONLY=1)
    target_compile_options(Vita3DS PRIVATE -Wall -Wextra -Werror -Wno-unused-parameter)
    target_link_libraries(Vita3DS PUBLIC VitaPICA::VitaPICA pthread m)
else()
    target_compile_options(Vita3DS PRIVATE
        -Wall -Wextra -Werror -Wno-unused-parameter
        -ffunction-sections -fdata-sections
        -mcpu=cortex-a9 -mtune=cortex-a9 -mfpu=neon
        -fomit-frame-pointer -fno-math-errno -fno-trapping-math
    )
    target_link_libraries(Vita3DS PUBLIC
        VitaPICA::VitaPICA
        SceKernelThreadMgr_stub
        SceSysmem_stub
        SceIofilemgr_stub
        SceRtc_stub
        SceAudio_stub
        m
    )
endif()

include(GNUInstallDirs)
include(CMakePackageConfigHelpers)

install(TARGETS Vita3DS
    EXPORT Vita3DSTargets
    ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
)
install(DIRECTORY include/vita3ds DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
install(FILES tools/v3ds_recomp.py DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/Vita3DS)
install(EXPORT Vita3DSTargets
    FILE Vita3DSTargets.cmake
    NAMESPACE Vita3DS::
    DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/Vita3DS
)
configure_package_config_file(
    cmake/Vita3DSConfig.cmake.in
    "${CMAKE_CURRENT_BINARY_DIR}/Vita3DSConfig.cmake"
    INSTALL_DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/Vita3DS
)
write_basic_package_version_file(
    "${CMAKE_CURRENT_BINARY_DIR}/Vita3DSConfigVersion.cmake"
    VERSION ${PROJECT_VERSION}
    COMPATIBILITY SameMajorVersion
)
install(FILES
    "${CMAKE_CURRENT_BINARY_DIR}/Vita3DSConfig.cmake"
    "${CMAKE_CURRENT_BINARY_DIR}/Vita3DSConfigVersion.cmake"
    DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/Vita3DS
)

if(VITA3DS_HOST_ONLY AND VITA3DS_BUILD_TESTS)
    enable_testing()
    add_executable(test_v3ds_core tests/test_v3ds_core.c)
    target_link_libraries(test_v3ds_core PRIVATE Vita3DS)
    target_compile_options(test_v3ds_core PRIVATE -UNDEBUG -Wall -Wextra -Werror -Wno-unused-parameter)
    add_test(NAME test_v3ds_core COMMAND test_v3ds_core)

    find_package(Python3 COMPONENTS Interpreter REQUIRED)
    set(V3DS_DEMO_3DSX "${CMAKE_CURRENT_BINARY_DIR}/guest_demo.3dsx")
    set(V3DS_GEN_DIR   "${CMAKE_CURRENT_BINARY_DIR}/guest_gen")
    add_custom_command(
        OUTPUT "${V3DS_DEMO_3DSX}"
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/examples/01_dualscreen_3d/build_guest_3dsx.py"
                -o "${V3DS_DEMO_3DSX}"
        DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/examples/01_dualscreen_3d/build_guest_3dsx.py"
        COMMENT "Assembling clean-room ARMv6K+VFPv2 guest_demo.3dsx"
    )
    add_custom_command(
        OUTPUT "${V3DS_GEN_DIR}/gen_meta.h" "${V3DS_GEN_DIR}/gen_00.cpp" "${V3DS_GEN_DIR}/gen_table.cpp"
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tools/v3ds_recomp.py"
                "${V3DS_DEMO_3DSX}" -o "${V3DS_GEN_DIR}" --chunks 1
        DEPENDS "${V3DS_DEMO_3DSX}" "${CMAKE_CURRENT_SOURCE_DIR}/tools/v3ds_recomp.py"
        COMMENT "Statically recompiling guest_demo.3dsx -> C++"
    )
    add_executable(test_v3ds_recomp
        tests/test_v3ds_recomp.cpp
        "${V3DS_GEN_DIR}/gen_00.cpp"
        "${V3DS_GEN_DIR}/gen_table.cpp"
    )
    target_include_directories(test_v3ds_recomp PRIVATE "${V3DS_GEN_DIR}")
    target_compile_definitions(test_v3ds_recomp PRIVATE V3DS_TEST_3DSX_PATH="${V3DS_DEMO_3DSX}")
    target_link_libraries(test_v3ds_recomp PRIVATE Vita3DS)
    target_compile_options(test_v3ds_recomp PRIVATE -UNDEBUG -Wall -Wextra -Wno-unused-parameter -Wno-unused-label)
    add_test(NAME test_v3ds_recomp COMMAND test_v3ds_recomp)
endif()
