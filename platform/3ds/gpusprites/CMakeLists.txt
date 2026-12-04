cmake_minimum_required(VERSION 3.13)

# Spike: the world drawn by the PICA200 as sprite quads (docs/3ds/gpu-sprites.md).
# Draws frames written by the PC tool `gpusprites --dump` (sdmc:/3ds/gpusprites/
# sceneN.bin, else the CIA's) in several configurations (palette lookup or
# RGBA5551 textures, 800x480 filtered or 400x240, one eye or both), times the
# CPU and the GPU, and saves the table (stats.txt, lut.txt) and the pictures
# (out-S-C.ppm) to sdmc:/3ds/gpusprites/.
#
# cmake -S platform/3ds/gpusprites -B build-3ds-gpusprites -DCMAKE_TOOLCHAIN_FILE=$DEVKITPRO/cmake/3DS.cmake
project(crusader-gpusprites CXX ASM)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

ctr_add_shader_library(sprite_shader sprite.v.pica)
dkp_add_embedded_binary_library(sprite_shader_bin sprite_shader)

add_executable(crusader-gpusprites main.cpp)
target_compile_options(crusader-gpusprites PRIVATE -O2 -Wall -Wextra)
target_link_libraries(crusader-gpusprites PRIVATE sprite_shader_bin citro3d ctru m)

ctr_generate_smdh(crusader-gpusprites.smdh
    NAME "Crusader sprite spike"
    DESCRIPTION "World as GPU sprite quads"
    AUTHOR "crusader-no-remorse-3ds"
    ICON "${CMAKE_CURRENT_SOURCE_DIR}/../meta/icon.png"
)
ctr_create_3dsx(crusader-gpusprites SMDH crusader-gpusprites.smdh)

# A CIA (FBI network install) with scenes in its RomFS, read when the SD
# card has none: GPUSPRITES_SCENES, `gpusprites --dump` files (;-separated),
# put there as scene0.bin, scene1.bin...
include(../cmake/cia.cmake)
set(GPUSPRITES_SCENES "" CACHE STRING "Scenes to bundle in the CIA (gpusprites --dump files)")
if(GPUSPRITES_SCENES)
    set(scene_files "")
    set(n 0)
    foreach(scene IN LISTS GPUSPRITES_SCENES)
        configure_file("${scene}" "${CMAKE_CURRENT_BINARY_DIR}/scenes/scene${n}.bin" COPYONLY)
        list(APPEND scene_files "${CMAKE_CURRENT_BINARY_DIR}/scenes/scene${n}.bin")
        math(EXPR n "${n} + 1")
    endforeach()
    crusader_add_cia(crusader-gpusprites-cia
        ELF crusader-gpusprites
        TITLE "Crusader sprite spike"
        DESCRIPTION "World as GPU sprite quads"
        PRODUCT_CODE CTR-H-CNRS
        UNIQUE_ID 0xC7A61
        ROMFS_FILES ${scene_files}
    )
endif()
