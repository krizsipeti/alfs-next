# Writes the source file that defines alfs::core::tool_version().
#
# Run by the alfs_version target on every build (cmake -P), so the version
# follows commits without a reconfigure. configure_file() rewrites OUTPUT only
# when its text changes, so an unchanged version recompiles nothing and a new
# commit recompiles just this one file.
#
# Variables (-D):
#   SOURCE_DIR       alfs-next source tree.
#   TEMPLATE         src/core/Version.cpp.in.
#   OUTPUT           Generated Version.cpp.
#   PROJECT_VERSION  Version from project() in CMakeLists.txt.
#   GIT_EXECUTABLE   git program, or empty to leave Git out.
cmake_minimum_required(VERSION 3.20)

foreach(required SOURCE_DIR TEMPLATE OUTPUT PROJECT_VERSION)
    if(NOT DEFINED ${required})
        message(FATAL_ERROR "version.cmake: ${required} is not set")
    endif()
endforeach()

set(ALFS_VERSION_STRING "${PROJECT_VERSION}")
# Only a checkout of alfs-next itself counts: a source tarball unpacked inside
# another Git repository must not report that repository's commit.
if(GIT_EXECUTABLE AND EXISTS "${SOURCE_DIR}/.git")
    execute_process(
        COMMAND "${GIT_EXECUTABLE}" -C "${SOURCE_DIR}" describe --always --dirty
        OUTPUT_VARIABLE git_describe
        OUTPUT_STRIP_TRAILING_WHITESPACE
        ERROR_QUIET
        RESULT_VARIABLE git_result)
    if(git_result EQUAL 0 AND NOT git_describe STREQUAL "")
        set(ALFS_VERSION_STRING "${PROJECT_VERSION} (${git_describe})")
    endif()
endif()

configure_file("${TEMPLATE}" "${OUTPUT}" @ONLY)
