# SPDX-FileCopyrightText: Copyright 2026 Lichii Emulator Project
# SPDX-License-Identifier: GPL-3.0-or-later

# Only these two: libretro-common's include folder also has its own Vulkan headers.
AddJsonPackage(NAME libretro-common DOWNLOAD_ONLY)
foreach(header libretro.h libretro_vulkan.h)
    configure_file("${libretro-common_SOURCE_DIR}/include/${header}" include/${header} COPYONLY)
endforeach()

add_library(lichii-libretro MODULE
    libretro.cpp
    libretro_sink.cpp
    libretro_sink.h
    libretro_video.cpp
    libretro_video.h
    vma.cpp
)

set_target_properties(lichii-libretro PROPERTIES
    PREFIX ""
    OUTPUT_NAME "lichii_libretro"
    LIBRARY_OUTPUT_DIRECTORY "${PROJECT_BINARY_DIR}/bin"
    LINK_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/link.version")

target_include_directories(lichii-libretro SYSTEM PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/include")
target_link_libraries(lichii-libretro PRIVATE
    audio_core common core hid_core input_common frontend_common network video_core
    ${PLATFORM_LIBRARIES} Threads::Threads)

# nodelete: the JIT's signal handlers and detached threads outlive retro_deinit, so the code has
# to stay mapped after the frontend's dlclose.
target_link_options(lichii-libretro PRIVATE
    "-Wl,--version-script=${CMAKE_CURRENT_SOURCE_DIR}/link.version"
    "-Wl,-z,nodelete"
    "-Wl,--no-undefined")

# needed for vma
set_source_files_properties(vma.cpp PROPERTIES COMPILE_OPTIONS
    "-Wno-conversion;-Wno-unused-variable;-Wno-unused-parameter;-Wno-missing-field-initializers")

create_target_directory_groups(lichii-libretro)
