cmake_minimum_required(VERSION 3.13)

# Spike: the 3D lighting on the GPU world renderer (docs/3ds/gpu-lighting.md).
# Draws frames written by the PC tool `gpulight --dump` (sdmc:/3ds/gpulight/
# sceneN.bin, else the CIA's): the items as quads of palette indices, lit into
# a 400x240 light buffer by the fragment lighting, the gamma through its
# tables, the palette lookup times the light. Times the CPU and the GPU,
# scores its pictures and saves stats.txt and out-S-C.ppm to sdmc:/3ds/gpulight/.
#
# cmake -S platform/3ds/gpulight -B build-3ds-gpulight -DCMAKE_TOOLCHAIN_FILE=$DEVKITPRO/cmake/3DS.cmake
project(crusader-gpulight CXX ASM)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

ctr_add_shader_library(light_shader light.v.pica)
dkp_add_embedded_binary_library(light_shader_bin light_shader)

add_executable(crusader-gpulight main.cpp)
target_compile_options(crusader-gpulight PRIVATE -O2 -fno-math-errno -Wall -Wextra)
target_link_libraries(crusader-gpulight PRIVATE light_shader_bin citro3d ctru m)

ctr_generate_smdh(crusader-gpulight.smdh
    NAME "Crusader GPU light spike"
    DESCRIPTION "Lighting on GPU sprites"
    AUTHOR "crusader-no-remorse-3ds"
    ICON "${CMAKE_CURRENT_SOURCE_DIR}/../meta/icon.png"
)
ctr_create_3dsx(crusader-gpulight SMDH crusader-gpulight.smdh)

# A CIA (FBI network install) with scenes in its RomFS, read when the SD
# card has none: GPULIGHT_SCENES, `gpulight --dump` files (;-separated),
# put there as scene0.bin, scene1.bin...
include(../cmake/cia.cmake)
set(GPULIGHT_SCENES "" CACHE STRING "Scenes to bundle in the CIA (gpulight --dump files)")
if(GPULIGHT_SCENES)
    set(scene_files "")
    set(n 0)
    foreach(scene IN LISTS GPULIGHT_SCENES)
        configure_file("${scene}" "${CMAKE_CURRENT_BINARY_DIR}/scenes/scene${n}.bin" COPYONLY)
        list(APPEND scene_files "${CMAKE_CURRENT_BINARY_DIR}/scenes/scene${n}.bin")
        math(EXPR n "${n} + 1")
    endforeach()
    crusader_add_cia(crusader-gpulight-cia
        ELF crusader-gpulight
        TITLE "Crusader GPU light spike"
        DESCRIPTION "Lighting on GPU sprites"
        PRODUCT_CODE CTR-H-CNRG
        UNIQUE_ID 0xC7A62
        ROMFS_FILES ${scene_files}
    )
endif()
