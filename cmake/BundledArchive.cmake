# Archive support for alfs-next: libarchive with zlib, bzip2, liblzma, and zstd.
#
# ALFS_BUNDLED_ARCHIVE=ON (default) builds the pinned git submodules
#   third_party/zlib, third_party/bzip2, third_party/xz, third_party/zstd,
#   third_party/libarchive
# as static, position-independent libraries with ExternalProject and links
# them into alfs-builder, so no tar, xz, gzip, bzip2, or zstd program and no
# compression development package is needed. bzip2 ships only a Makefile, so
# cmake/bzip2/CMakeLists.txt builds its library.
# ALFS_BUNDLED_ARCHIVE=OFF uses the system libarchive instead.
#
# Provides the interface target alfs_archive.

option(ALFS_BUNDLED_ARCHIVE "Build libarchive and its compressors from third_party/" ON)

add_library(alfs_archive INTERFACE)

if(NOT ALFS_BUNDLED_ARCHIVE)
    find_package(LibArchive 3.3 REQUIRED)
    target_link_libraries(alfs_archive INTERFACE LibArchive::LibArchive)
    return()
endif()

include(ExternalProject)
find_package(Git QUIET)

set(ALFS_ARCHIVE_SOURCES ${PROJECT_SOURCE_DIR}/third_party)
foreach(dependency zlib bzip2 xz zstd libarchive)
    if(NOT EXISTS ${ALFS_ARCHIVE_SOURCES}/${dependency}/CMakeLists.txt AND
       NOT EXISTS ${ALFS_ARCHIVE_SOURCES}/${dependency}/build/cmake/CMakeLists.txt AND
       NOT EXISTS ${ALFS_ARCHIVE_SOURCES}/${dependency}/bzlib.c)
        message(FATAL_ERROR
            "third_party/${dependency} is missing. Run 'git submodule update --init "
            "--recursive', or configure with -DALFS_BUNDLED_ARCHIVE=OFF to use the "
            "system libarchive.")
    endif()
endforeach()

# ExternalProject runs its steps once and keeps their stamps: after a
# submodule moves to another commit, an existing build tree would go on
# linking the old library. Each submodule's commit goes into a file that
# changes only with it (the download and configure steps depend on it), and
# its HEAD becomes a configure dependency, so a checkout of another commit
# re-runs CMake, then the steps. Outside a git checkout nothing is tracked.
set(ALFS_ARCHIVE_REVISIONS ${CMAKE_BINARY_DIR}/third_party/revisions)
foreach(dependency zlib bzip2 xz zstd libarchive)
    set(revision "untracked")
    if(GIT_FOUND)
        execute_process(
            COMMAND ${GIT_EXECUTABLE} -C ${ALFS_ARCHIVE_SOURCES}/${dependency}
                    rev-parse HEAD --absolute-git-dir
            OUTPUT_VARIABLE git_output
            RESULT_VARIABLE git_result
            ERROR_QUIET OUTPUT_STRIP_TRAILING_WHITESPACE)
        if(git_result EQUAL 0)
            string(REPLACE "\n" ";" git_output "${git_output}")
            list(GET git_output 0 revision)
            list(GET git_output 1 git_directory)
            if(EXISTS ${git_directory}/HEAD)
                set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
                             ${git_directory}/HEAD)
            endif()
        endif()
    endif()
    # file(CONFIGURE) rewrites the file only when its content changes.
    file(CONFIGURE OUTPUT ${ALFS_ARCHIVE_REVISIONS}/${dependency}.txt
         CONTENT "${revision}\n")
endforeach()

set(ALFS_ARCHIVE_PREFIX ${CMAKE_BINARY_DIR}/third_party/archive)
file(MAKE_DIRECTORY ${ALFS_ARCHIVE_PREFIX}/include)
set(ALFS_ARCHIVE_LIBDIR ${ALFS_ARCHIVE_PREFIX}/lib)

# Settings shared by every bundled build: static, PIC (alfs-builder is a PIE),
# optimized, installed into one private prefix.
set(ALFS_ARCHIVE_COMMON_ARGS
    -DCMAKE_BUILD_TYPE=Release
    -DCMAKE_C_COMPILER=${CMAKE_C_COMPILER}
    -DCMAKE_INSTALL_PREFIX=${ALFS_ARCHIVE_PREFIX}
    -DCMAKE_INSTALL_LIBDIR=lib
    -DCMAKE_PREFIX_PATH=${ALFS_ARCHIVE_PREFIX}
    -DCMAKE_POSITION_INDEPENDENT_CODE=ON
    -DBUILD_SHARED_LIBS=OFF
    -DBUILD_TESTING=OFF)
# A compiler launcher such as ccache caches the bundled libraries too. It goes
# through the initial cache, which keeps a launcher with arguments one list.
set(ALFS_ARCHIVE_CACHE_ARGS "")
foreach(language C CXX)
    if(CMAKE_${language}_COMPILER_LAUNCHER)
        list(APPEND ALFS_ARCHIVE_CACHE_ARGS
             -DCMAKE_${language}_COMPILER_LAUNCHER:STRING=${CMAKE_${language}_COMPILER_LAUNCHER})
    endif()
endforeach()

# zlib's CMakeLists renames zconf.h inside its source tree for out-of-source
# builds, which would leave the submodule modified; build from a copy instead.
ExternalProject_Add(alfs_ext_zlib
    DOWNLOAD_COMMAND ${CMAKE_COMMAND} -E copy_directory
        ${ALFS_ARCHIVE_SOURCES}/zlib ${CMAKE_BINARY_DIR}/third_party/zlib-src
    SOURCE_DIR ${CMAKE_BINARY_DIR}/third_party/zlib-src
    CMAKE_CACHE_ARGS ${ALFS_ARCHIVE_CACHE_ARGS}
    CMAKE_ARGS ${ALFS_ARCHIVE_COMMON_ARGS}
        -DZLIB_BUILD_TESTING=OFF
        -DZLIB_BUILD_SHARED=OFF
    BUILD_BYPRODUCTS ${ALFS_ARCHIVE_LIBDIR}/libz.a
    UPDATE_COMMAND ""
    INSTALL_DIR ${ALFS_ARCHIVE_PREFIX})

ExternalProject_Add(alfs_ext_bzip2
    SOURCE_DIR ${PROJECT_SOURCE_DIR}/cmake/bzip2
    CMAKE_CACHE_ARGS ${ALFS_ARCHIVE_CACHE_ARGS}
    CMAKE_ARGS ${ALFS_ARCHIVE_COMMON_ARGS}
        -DBZIP2_SOURCE_DIR=${ALFS_ARCHIVE_SOURCES}/bzip2
    BUILD_BYPRODUCTS ${ALFS_ARCHIVE_LIBDIR}/libbz2.a
    UPDATE_COMMAND ""
    INSTALL_DIR ${ALFS_ARCHIVE_PREFIX})

ExternalProject_Add(alfs_ext_xz
    SOURCE_DIR ${ALFS_ARCHIVE_SOURCES}/xz
    CMAKE_CACHE_ARGS ${ALFS_ARCHIVE_CACHE_ARGS}
    CMAKE_ARGS ${ALFS_ARCHIVE_COMMON_ARGS}
        -DXZ_NLS=OFF
        -DXZ_DOC=OFF
        -DXZ_TOOL_XZ=OFF
        -DXZ_TOOL_XZDEC=OFF
        -DXZ_TOOL_LZMADEC=OFF
        -DXZ_TOOL_LZMAINFO=OFF
        -DXZ_TOOL_SCRIPTS=OFF
        -DXZ_TOOL_SYMLINKS=OFF
        -DXZ_TOOL_SYMLINKS_LZMA=OFF
    BUILD_BYPRODUCTS ${ALFS_ARCHIVE_LIBDIR}/liblzma.a
    UPDATE_COMMAND ""
    INSTALL_DIR ${ALFS_ARCHIVE_PREFIX})

ExternalProject_Add(alfs_ext_zstd
    SOURCE_DIR ${ALFS_ARCHIVE_SOURCES}/zstd
    SOURCE_SUBDIR build/cmake
    CMAKE_CACHE_ARGS ${ALFS_ARCHIVE_CACHE_ARGS}
    CMAKE_ARGS ${ALFS_ARCHIVE_COMMON_ARGS}
        -DZSTD_BUILD_STATIC=ON
        -DZSTD_BUILD_SHARED=OFF
        -DZSTD_BUILD_PROGRAMS=OFF
        -DZSTD_BUILD_TESTS=OFF
        -DZSTD_BUILD_CONTRIB=OFF
        -DZSTD_LEGACY_SUPPORT=OFF
        -DZSTD_MULTITHREAD_SUPPORT=ON
    BUILD_BYPRODUCTS ${ALFS_ARCHIVE_LIBDIR}/libzstd.a
    UPDATE_COMMAND ""
    INSTALL_DIR ${ALFS_ARCHIVE_PREFIX})

ExternalProject_Add(alfs_ext_libarchive
    SOURCE_DIR ${ALFS_ARCHIVE_SOURCES}/libarchive
    DEPENDS alfs_ext_zlib alfs_ext_bzip2 alfs_ext_xz alfs_ext_zstd
    CMAKE_CACHE_ARGS ${ALFS_ARCHIVE_CACHE_ARGS}
    CMAKE_ARGS ${ALFS_ARCHIVE_COMMON_ARGS}
        -DZLIB_ROOT=${ALFS_ARCHIVE_PREFIX}
        -DZLIB_INCLUDE_DIR=${ALFS_ARCHIVE_PREFIX}/include
        -DZLIB_LIBRARY=${ALFS_ARCHIVE_LIBDIR}/libz.a
        -DLIBLZMA_INCLUDE_DIR=${ALFS_ARCHIVE_PREFIX}/include
        -DLIBLZMA_LIBRARY=${ALFS_ARCHIVE_LIBDIR}/liblzma.a
        -DZSTD_INCLUDE_DIR=${ALFS_ARCHIVE_PREFIX}/include
        -DZSTD_LIBRARY=${ALFS_ARCHIVE_LIBDIR}/libzstd.a
        -DBZIP2_INCLUDE_DIR=${ALFS_ARCHIVE_PREFIX}/include
        -DBZIP2_LIBRARY=${ALFS_ARCHIVE_LIBDIR}/libbz2.a
        -DBZIP2_LIBRARY_RELEASE=${ALFS_ARCHIVE_LIBDIR}/libbz2.a
        -DENABLE_ZLIB=ON
        -DENABLE_LZMA=ON
        -DENABLE_ZSTD=ON
        -DENABLE_BZip2=ON
        -DENABLE_XATTR=ON
        -DENABLE_ACL=OFF
        -DENABLE_ICONV=ON
        -DENABLE_OPENSSL=OFF
        -DENABLE_MBEDTLS=OFF
        -DENABLE_NETTLE=OFF
        -DENABLE_MD=OFF
        -DENABLE_LIBB2=OFF
        -DENABLE_LZ4=OFF
        -DENABLE_LZO=OFF
        -DENABLE_LIBXML2=OFF
        -DENABLE_BSDXML=OFF
        -DENABLE_EXPAT=OFF
        -DENABLE_PCREPOSIX=OFF
        -DENABLE_PCRE2POSIX=OFF
        -DENABLE_LIBGCC=OFF
        -DENABLE_CNG=OFF
        -DENABLE_TAR=OFF
        -DENABLE_CPIO=OFF
        -DENABLE_CAT=OFF
        -DENABLE_UNZIP=OFF
        -DENABLE_TEST=OFF
        -DENABLE_WERROR=OFF
        -DENABLE_INSTALL=ON
    BUILD_BYPRODUCTS ${ALFS_ARCHIVE_LIBDIR}/libarchive.a
    UPDATE_COMMAND ""
    INSTALL_DIR ${ALFS_ARCHIVE_PREFIX})

# Rebuild a bundled library when its submodule moves (see the revision files above).
ExternalProject_Add_StepDependencies(alfs_ext_zlib download ${ALFS_ARCHIVE_REVISIONS}/zlib.txt)
foreach(dependency zlib bzip2 xz zstd libarchive)
    ExternalProject_Add_StepDependencies(alfs_ext_${dependency} configure
                                         ${ALFS_ARCHIVE_REVISIONS}/${dependency}.txt)
endforeach()

target_include_directories(alfs_archive INTERFACE ${ALFS_ARCHIVE_PREFIX}/include)
target_link_libraries(alfs_archive INTERFACE
    ${ALFS_ARCHIVE_LIBDIR}/libarchive.a
    ${ALFS_ARCHIVE_LIBDIR}/libzstd.a
    ${ALFS_ARCHIVE_LIBDIR}/liblzma.a
    ${ALFS_ARCHIVE_LIBDIR}/libbz2.a
    ${ALFS_ARCHIVE_LIBDIR}/libz.a
    Threads::Threads)
add_dependencies(alfs_archive alfs_ext_libarchive)
