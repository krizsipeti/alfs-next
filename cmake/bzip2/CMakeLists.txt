# Builds the static libbz2 from the bzip2 1.0.x sources, which ship only a
# Makefile. Used by cmake/BundledArchive.cmake through ExternalProject with
# -DBZIP2_SOURCE_DIR=<third_party/bzip2>.
cmake_minimum_required(VERSION 3.20)
project(alfs_bzip2 LANGUAGES C)

if(NOT BZIP2_SOURCE_DIR OR NOT EXISTS ${BZIP2_SOURCE_DIR}/bzlib.c)
    message(FATAL_ERROR "BZIP2_SOURCE_DIR must point to the bzip2 sources.")
endif()

add_library(bz2 STATIC
    ${BZIP2_SOURCE_DIR}/blocksort.c
    ${BZIP2_SOURCE_DIR}/huffman.c
    ${BZIP2_SOURCE_DIR}/crctable.c
    ${BZIP2_SOURCE_DIR}/randtable.c
    ${BZIP2_SOURCE_DIR}/compress.c
    ${BZIP2_SOURCE_DIR}/decompress.c
    ${BZIP2_SOURCE_DIR}/bzlib.c)
target_include_directories(bz2 PUBLIC ${BZIP2_SOURCE_DIR})
target_compile_definitions(bz2 PRIVATE _FILE_OFFSET_BITS=64)

include(GNUInstallDirs)
install(TARGETS bz2 ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR})
install(FILES ${BZIP2_SOURCE_DIR}/bzlib.h DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
