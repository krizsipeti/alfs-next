# Bundled Bubblewrap for alfs-next.
#
# ALFS_BUNDLED_BWRAP=ON (default) builds the pinned git submodule
# third_party/bubblewrap as libexec/alfs-next/bwrap (next to alfs-builder in
# the build tree, under ${CMAKE_INSTALL_LIBEXECDIR}/alfs-next when installed).
# alfs-next then always has a Bubblewrap with --disable-userns and --overlay,
# whatever the distribution ships. It runs unprivileged in user namespaces
# only: it is never installed set-user-ID. SELinux support is not built, and
# a small <sys/capability.h> (cmake/bubblewrap/include) with cap_from_name()
# (cmake/bubblewrap/cap_from_name.c) replaces libcap. ALFS_BUNDLED_BWRAP=OFF uses the bwrap found on PATH.

option(ALFS_BUNDLED_BWRAP "Build Bubblewrap from third_party/bubblewrap" ON)
if(NOT ALFS_BUNDLED_BWRAP)
    return()
endif()

set(ALFS_BWRAP_SOURCE_DIR ${PROJECT_SOURCE_DIR}/third_party/bubblewrap)
if(NOT EXISTS ${ALFS_BWRAP_SOURCE_DIR}/bubblewrap.c)
    message(FATAL_ERROR
        "third_party/bubblewrap is missing. Run 'git submodule update --init "
        "--recursive', or configure with -DALFS_BUNDLED_BWRAP=OFF to use the "
        "system bwrap.")
endif()

# Version from upstream's meson.build (a line "version : 'X.Y.Z'").
file(STRINGS ${ALFS_BWRAP_SOURCE_DIR}/meson.build ALFS_BWRAP_VERSION_LINE
     REGEX "^[ \t]*version[ \t]*:[ \t]*'[0-9.]+'" LIMIT_COUNT 1)
string(REGEX MATCH "[0-9]+(\\.[0-9]+)+" ALFS_BWRAP_VERSION "${ALFS_BWRAP_VERSION_LINE}")
if(NOT ALFS_BWRAP_VERSION)
    message(FATAL_ERROR "Unable to read the Bubblewrap version from meson.build.")
endif()
configure_file(${PROJECT_SOURCE_DIR}/cmake/bubblewrap/config.h.in
               ${CMAKE_BINARY_DIR}/bubblewrap/config.h @ONLY)

# Upstream's source list; chroot_realpath.c and safe_openat.c are 0.12+.
set(ALFS_BWRAP_SOURCES bubblewrap.c bind-mount.c network.c utils.c)
foreach(optional_source chroot_realpath.c safe_openat.c)
    if(EXISTS ${ALFS_BWRAP_SOURCE_DIR}/${optional_source})
        list(APPEND ALFS_BWRAP_SOURCES ${optional_source})
    endif()
endforeach()
list(TRANSFORM ALFS_BWRAP_SOURCES PREPEND ${ALFS_BWRAP_SOURCE_DIR}/)

add_executable(alfs_bwrap ${ALFS_BWRAP_SOURCES}
    ${PROJECT_SOURCE_DIR}/cmake/bubblewrap/cap_from_name.c)
set_target_properties(alfs_bwrap PROPERTIES
    OUTPUT_NAME bwrap
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/libexec/alfs-next)
target_include_directories(alfs_bwrap PRIVATE
    ${PROJECT_SOURCE_DIR}/cmake/bubblewrap/include
    ${CMAKE_BINARY_DIR}/bubblewrap
    ${ALFS_BWRAP_SOURCE_DIR})
target_compile_definitions(alfs_bwrap PRIVATE _GNU_SOURCE)
# Upstream builds with warning_level=2; keep its sources quiet otherwise.
target_compile_options(alfs_bwrap PRIVATE -Wall -Wextra -Wno-missing-field-initializers)
# cap_from_name.c is ours, not vendored: hold it to the project's own warning
# flags, -Werror among them when ALFS_WARNINGS_AS_ERRORS is ON (CI).
set_source_files_properties(${PROJECT_SOURCE_DIR}/cmake/bubblewrap/cap_from_name.c
    PROPERTIES COMPILE_OPTIONS "${ALFS_WARNING_FLAGS}")

install(TARGETS alfs_bwrap
        RUNTIME DESTINATION ${CMAKE_INSTALL_LIBEXECDIR}/alfs-next
        PERMISSIONS OWNER_READ OWNER_WRITE OWNER_EXECUTE
                    GROUP_READ GROUP_EXECUTE WORLD_READ WORLD_EXECUTE)
# The installed bwrap is LGPL software: its license travels with it.
install(FILES ${ALFS_BWRAP_SOURCE_DIR}/COPYING
        DESTINATION ${CMAKE_INSTALL_DOCDIR}/bubblewrap)
