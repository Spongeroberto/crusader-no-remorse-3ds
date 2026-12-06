cmake_minimum_required(VERSION 3.21)

# The Crusader 3DS installer, for Windows and Linux: makes the CIA from the
# player's own copy of the game and installs it over the network with FBI
# (installer_main.cpp). Built with the computer's own compiler, from
# upstream's libraries and its Dear ImGui (CRUSADER_BUILD_EDITOR).
#
# cmake -S platform/3ds/installer -B build-3ds-installer -DCMAKE_BUILD_TYPE=Release \
#       [-DCRUSADER_INSTALLER_FILES_DIR=<build-3ds-game>/installer-files]
#
# It reads the CIA's other parts from a "3ds-files" folder next to it
# (crusader_installer_files in ../cmake/cia.cmake, with makerom added), else
# from CRUSADER_INSTALLER_FILES_DIR, for runs from the build folder.
project(crusader-3ds-installer C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

set(repo "${CMAKE_CURRENT_SOURCE_DIR}/../../..")
set(CRUSADER_BUILD_EDITOR ON CACHE BOOL "" FORCE)
add_subdirectory("${repo}" engine EXCLUDE_FROM_ALL)

set(CRUSADER_INSTALLER_FILES_DIR "" CACHE PATH "The 3ds-files folder used when none is next to the installer")
set(CRUSADER_INSTALLER_VERSION "dev" CACHE STRING "The version in the window's title (a release: its tag's)")

set(sources installer_main.cpp cia_build.cpp fbi_install.cpp folder_dialog.cpp run_process.cpp)
if(WIN32)
    # A window program: no console opens with it (main() attaches to the
    # console of the command line it was started from, if any).
    add_executable(crusader-3ds-installer WIN32 ${sources} "${repo}/src/game/res/crusader.rc")
    target_link_libraries(crusader-3ds-installer PRIVATE ws2_32 ole32 shell32 uuid)
    if(MSVC)
        target_link_options(crusader-3ds-installer PRIVATE /ENTRY:mainCRTStartup)
    endif()
else()
    add_executable(crusader-3ds-installer ${sources})
endif()
target_link_libraries(crusader-3ds-installer PRIVATE crusader_core imgui)
target_compile_definitions(crusader-3ds-installer PRIVATE CRUSADER_INSTALLER_VERSION="${CRUSADER_INSTALLER_VERSION}")
if(CRUSADER_INSTALLER_FILES_DIR)
    target_compile_definitions(crusader-3ds-installer PRIVATE
        CRUSADER_INSTALLER_FILES_DIR="${CRUSADER_INSTALLER_FILES_DIR}")
endif()
