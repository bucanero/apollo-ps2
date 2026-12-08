cmake_minimum_required(VERSION 3.5)

if(NOT DEFINED CMAKE_TOOLCHAIN_FILE)
  if(NOT DEFINED ENV{PS2DEV})
    message(FATAL_ERROR "Please define PS2DEV to point to your SDK path!")
  endif()
endif()

project(apollo-ps2.elf C ASM)

find_package(SDL2 REQUIRED)
find_package(CURL REQUIRED)

option(APOLLO_ENABLE_LOGGING "enables debug logging over udp multicast" OFF)

if(APOLLO_ENABLE_LOGGING)
  set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} -DAPOLLO_ENABLE_LOGGING")
endif()

set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} -std=gnu11")
set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -std=c++11")
set(CMAKE_EXE_LINKER_FLAGS "${CMAKE_EXE_LINKER_FLAGS} -s")
# Race-free timed semaphore waits for lwIP, SDL and pthreads (see source/waitsema.c)
set(CMAKE_EXE_LINKER_FLAGS "${CMAKE_EXE_LINKER_FLAGS} -Wl,--wrap=WaitSemaEx")
# SDL's startup must not load the MX4SIO driver: it takes Memory Card slot 2 (see source/mx4sio.c)
set(CMAKE_EXE_LINKER_FLAGS "${CMAKE_EXE_LINKER_FLAGS} -Wl,--wrap=init_mx4sio_driver")
# Cache files in RAM when there's no USB storage (see source/ramcache.c)
set(CMAKE_EXE_LINKER_FLAGS "${CMAKE_EXE_LINKER_FLAGS} -Wl,--wrap=fopen,--wrap=stat,--wrap=remove,--wrap=unlink,--wrap=chmod,--wrap=mkdir,--wrap=open,--wrap=read,--wrap=lseek,--wrap=close")
# udpfs:/ also needs write() and the directory calls (see source/udpfs_vfs.c); OFF = udpfs:/ can't list folders
option(UDPFS_WRAP_DIRS "Wrap write/opendir/readdir/closedir/rmdir for udpfs:/" ON)
if(UDPFS_WRAP_DIRS)
  set(CMAKE_EXE_LINKER_FLAGS "${CMAKE_EXE_LINKER_FLAGS} -Wl,--wrap=write,--wrap=opendir,--wrap=readdir,--wrap=closedir,--wrap=rmdir")
  add_definitions(-DUDPFS_WRAP_DIRS)
endif()

include_directories(
  include
  $ENV{PS2SDK}/ports/include/freetype2
)

link_directories(
  libs
)

# Embeds a file in the ELF as _binary_<sym>_start / _binary_<sym>_size (the
# names "ld -b binary" gives). It's assembled with .incbin, so the object gets
# the toolchain's ABI flags; and 64-byte aligned, since embedded IRX modules are
# DMA'd to the IOP (SifExecModuleBuffer) and don't load from a misaligned address.
function(embed_binary out_var file sym)
  set(asm ${CMAKE_CURRENT_BINARY_DIR}/embed/${sym}.S)
  file(WRITE ${asm}
    "\t.section .rodata\n"
    "\t.balign 64\n"
    "\t.global _binary_${sym}_start\n"
    "\t.global _binary_${sym}_end\n"
    "\t.global _binary_${sym}_size\n"
    "_binary_${sym}_start:\n"
    "\t.incbin \"${file}\"\n"
    "_binary_${sym}_end:\n"
    "\t.set _binary_${sym}_size, _binary_${sym}_end - _binary_${sym}_start\n")
  # rebuilt when the file changes (or is generated first, for custom command outputs)
  set_source_files_properties(${asm} PROPERTIES OBJECT_DEPENDS ${file})
  set(${out_var} ${asm} PARENT_SCOPE)
endfunction()

# data/<name>.<ext> as _binary_data_<name>_<ext>_*
function(add_resources out_var)
  set(result)
  foreach(in_f ${ARGN})
    string(MAKE_C_IDENTIFIER "${in_f}" sym)
    embed_binary(obj ${CMAKE_SOURCE_DIR}/${in_f} ${sym})
    list(APPEND result ${obj})
  endforeach()
  set(${out_var} "${result}" PARENT_SCOPE)
endfunction()

file(GLOB res_files RELATIVE
  ${CMAKE_SOURCE_DIR}
  data/*.png
  data/*.ahx
)
add_resources(apollo_res ${res_files})

# IOP module for raw memory card access (full card dump/restore), built from source
set(MCIMAGE_DIR ${CMAKE_SOURCE_DIR}/iop/mcimage)
add_custom_command(OUTPUT ${CMAKE_CURRENT_BINARY_DIR}/mcimage.irx
  COMMAND make -C ${MCIMAGE_DIR} IOP_OBJS_DIR=${CMAKE_CURRENT_BINARY_DIR}/mcimage/ IOP_BIN=${CMAKE_CURRENT_BINARY_DIR}/mcimage.irx
  DEPENDS ${MCIMAGE_DIR}/mcimage.c ${MCIMAGE_DIR}/imports.lst ${MCIMAGE_DIR}/irx_imports.h ${MCIMAGE_DIR}/Makefile include/mcimage_rpc.h
  WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}
  COMMENT "Building IOP module mcimage.irx"
  VERBATIM
)
embed_binary(MCIMAGE_OBJ ${CMAKE_CURRENT_BINARY_DIR}/mcimage.irx mcimage_irx)

# Optional: PS1 + PS2 save patches embedded in the ELF, used when a patch isn't
# in APOLLO/DATA/ (USB) or on an Apollo disc. Point APOLLO_PATCHES_DIR at an
# apollo-patches checkout; the files go in the zip flat, like the disc's PATCHES/.
set(APOLLO_PATCHES_DIR "" CACHE PATH "apollo-patches checkout to embed PS1/PS2 .savepatch files from")
set(PATCHES_OBJ)
if(APOLLO_PATCHES_DIR)
  file(GLOB patch_files ${APOLLO_PATCHES_DIR}/PS1/*.savepatch ${APOLLO_PATCHES_DIR}/PS2/*.savepatch)
  if(NOT patch_files)
    message(FATAL_ERROR "No PS1/PS2 .savepatch files found in ${APOLLO_PATCHES_DIR}")
  endif()

  set(patch_names)
  foreach(f ${patch_files})
    get_filename_component(n ${f} NAME)
    list(APPEND patch_names ${n})
  endforeach()
  set(unique_names ${patch_names})
  list(REMOVE_DUPLICATES unique_names)
  list(LENGTH patch_names n_all)
  list(LENGTH unique_names n_unique)
  if(NOT n_all EQUAL n_unique)
    message(FATAL_ERROR "A title ID has a .savepatch in both PS1/ and PS2/ of ${APOLLO_PATCHES_DIR}")
  endif()
  message(STATUS "Embedding ${n_all} save patches from ${APOLLO_PATCHES_DIR}")

  # The Python modules those patches' [python:] codes import (and the modules
  # these import in turn), from apollo-patches/python/, go in the zip's python/
  # folder. Most of python/ is for PS3/PS4 games, so it isn't embedded whole.
  set(py_files)
  set(py_names)
  set(py_scan ${patch_files})
  while(py_scan)
    set(py_next)
    foreach(f ${py_scan})
      file(STRINGS ${f} py_lines REGEX "^[ \t]*(import|from)[ \t]+[A-Za-z_]")
      foreach(l ${py_lines})
        # "import a as b, c" / "from a import b": the module names only
        string(REGEX REPLACE "^[ \t]*from[ \t]+([A-Za-z0-9_]+).*$" "\\1" l "${l}")
        string(REGEX REPLACE "^[ \t]*import[ \t]+" "" l "${l}")
        string(REGEX REPLACE "[ \t]+as[ \t]+[A-Za-z0-9_]+" "" l "${l}")
        string(REGEX REPLACE "[ \t#].*$" "" l "${l}")
        string(REPLACE "," ";" mods "${l}")
        foreach(m ${mods})
          set(py ${APOLLO_PATCHES_DIR}/python/${m}.py)
          list(FIND py_names "${m}" seen)
          if(EXISTS ${py} AND seen EQUAL -1)
            list(APPEND py_names ${m})
            list(APPEND py_files ${py})
            list(APPEND py_next ${py})
          endif()
        endforeach()
      endforeach()
    endforeach()
    set(py_scan ${py_next})
  endwhile()
  set(py_zip_names)
  foreach(m ${py_names})
    list(APPEND py_zip_names python/${m}.py)
  endforeach()
  list(LENGTH py_names n_py)
  message(STATUS "Embedding ${n_py} Python modules: ${py_names}")

  set(PATCHES_STAGE ${CMAKE_CURRENT_BINARY_DIR}/patches)
  add_custom_command(OUTPUT ${CMAKE_CURRENT_BINARY_DIR}/patches.zip
    COMMAND ${CMAKE_COMMAND} -E remove_directory ${PATCHES_STAGE}
    COMMAND ${CMAKE_COMMAND} -E make_directory ${PATCHES_STAGE}/python
    COMMAND ${CMAKE_COMMAND} -E copy ${patch_files} ${PATCHES_STAGE}
    COMMAND ${CMAKE_COMMAND} -E copy ${py_files} ${PATCHES_STAGE}/python
    COMMAND ${CMAKE_COMMAND} -E chdir ${PATCHES_STAGE} ${CMAKE_COMMAND} -E tar cf ${CMAKE_CURRENT_BINARY_DIR}/patches.zip --format=zip ${patch_names} ${py_zip_names}
    DEPENDS ${patch_files} ${py_files}
    WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}
    COMMENT "Embedding save patches (patches.zip)"
    VERBATIM
  )
  embed_binary(PATCHES_OBJ ${CMAKE_CURRENT_BINARY_DIR}/patches.zip patches_zip)
  add_definitions(-DAPOLLO_EMBEDDED_PATCHES)
endif()

# Translations (data/langs/lang_xx.po), embedded in the ELF as a zip. The
# copies in the zip have only the msgid/msgstr lines (tools/strip_po.cmake):
# ~25% smaller, mini18n skips the rest anyway.
file(GLOB lang_paths ${CMAKE_SOURCE_DIR}/data/langs/lang_*.po)
file(GLOB lang_files RELATIVE ${CMAKE_SOURCE_DIR}/data/langs ${CMAKE_SOURCE_DIR}/data/langs/lang_*.po)
set(LANGS_STAGE ${CMAKE_CURRENT_BINARY_DIR}/langs)
set(strip_cmds)
foreach(f ${lang_files})
  list(APPEND strip_cmds COMMAND ${CMAKE_COMMAND} -DIN=${CMAKE_SOURCE_DIR}/data/langs/${f} -DOUT=${LANGS_STAGE}/${f} -P ${CMAKE_SOURCE_DIR}/tools/strip_po.cmake)
endforeach()
add_custom_command(OUTPUT ${CMAKE_CURRENT_BINARY_DIR}/langs.zip
  COMMAND ${CMAKE_COMMAND} -E remove_directory ${LANGS_STAGE}
  COMMAND ${CMAKE_COMMAND} -E make_directory ${LANGS_STAGE}
  ${strip_cmds}
  COMMAND ${CMAKE_COMMAND} -E chdir ${LANGS_STAGE} ${CMAKE_COMMAND} -E tar cf ${CMAKE_CURRENT_BINARY_DIR}/langs.zip --format=zip ${lang_files}
  DEPENDS ${lang_paths} ${CMAKE_SOURCE_DIR}/tools/strip_po.cmake
  WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}
  COMMENT "Embedding translations (langs.zip)"
  VERBATIM
)
embed_binary(LANGS_OBJ ${CMAKE_CURRENT_BINARY_DIR}/langs.zip langs_zip)

add_executable(${PROJECT_NAME}
  ${PATCHES_OBJ}
  ${LANGS_OBJ}
  ${apollo_res}
  ${MCIMAGE_OBJ}
  source/common.c
  source/waitsema.c
  source/dialog.c
  source/draw.c
  source/exec_cmd.c
  source/http.c
  source/ramcache.c
  source/udpfs_client.c
  source/udpfs_vfs.c
  source/libfont.c
  source/lzari.c
  source/main.c
  source/mx4sio.c
  source/menu_hex.c
  source/menu_about.c
  source/menu_cheats.c
  source/menu_options.c
  source/menu_main.c
  source/saves.c
  source/music.c
  source/ahx_player.c
  source/settings.c
  source/mcio.c
  source/ttf_fonts.c
  source/util.c
  source/ps1card.c
  source/ps2pad.c
  source/ps2icon.c
  source/ps2render.c
  source/import_ps2.c
  source/import_ps1.c
  source/mc_image.c
  source/psv_resign.c
  source/sjis.c
  source/zip_util.c
)

target_link_libraries(${PROJECT_NAME}
  ${SDL2_LIBRARIES}
  CURL::libcurl
  apollo
  polarssl
  dbglogger
  mini18n
  freetype
  png
  zip
  lzma
  mc
  elf-loader
#  un7zip
  z
  socket
  ps2ip
  netman
)

add_custom_target(packelf
  COMMAND @echo "Packing release ELF ..."
  COMMAND $ENV{PS2DEV}/bin/ps2-packer-lite ${PROJECT_NAME} APOLLO.ELF
  DEPENDS ${PROJECT_NAME}
)

# Release package: apollo-ps2.zip with the APOLLO-99PS2/ memory card folder
add_custom_target(release
  COMMAND ${CMAKE_COMMAND} -E echo "Creating apollo-ps2.zip ..."
  COMMAND ${CMAKE_COMMAND} -E remove_directory APOLLO-99PS2
  COMMAND ${CMAKE_COMMAND} -E make_directory APOLLO-99PS2
  COMMAND ${CMAKE_COMMAND} -E copy APOLLO.ELF APOLLO-99PS2/APOLLO.ELF
  COMMAND ${CMAKE_COMMAND} -E copy ${CMAKE_SOURCE_DIR}/icon.sys ${CMAKE_SOURCE_DIR}/icon.ico APOLLO-99PS2/
  COMMAND ${CMAKE_COMMAND} -E remove -f apollo-ps2.zip
  COMMAND ${CMAKE_COMMAND} -E tar cf apollo-ps2.zip --format=zip APOLLO-99PS2
  DEPENDS packelf
  WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}
)
