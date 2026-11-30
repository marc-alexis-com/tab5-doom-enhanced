cmake_minimum_required(VERSION 3.16)

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(m5doom)

# The WAD of the flash partition is yours, never part of this repository: pass it with
# idf.py -DDOOM_WAD=/path/to/DOOM1.WAD flash (the shareware, or Freedoom). Without it, `flash`
# leaves that partition as it is.
set(DOOM_WAD "" CACHE FILEPATH "IWAD written to the wad partition by idf.py flash")
if(DOOM_WAD)
    esptool_py_flash_to_partition(flash wad "${DOOM_WAD}")
endif()

# Deliberately reset savegames on every full `idf.py flash`, even when flashing
# the same firmware. app-flash alone preserves saves. Never source this image
# from user files: this directory is build-generated and empty.
file(MAKE_DIRECTORY "${CMAKE_BINARY_DIR}/empty_saves")
file(GLOB save_seed_files "${CMAKE_BINARY_DIR}/empty_saves/*")
if(save_seed_files)
    message(FATAL_ERROR "empty_saves must contain no files; refusing to seed private save data")
endif()
spiffs_create_partition_image(saves "${CMAKE_BINARY_DIR}/empty_saves" FLASH_IN_PROJECT)
