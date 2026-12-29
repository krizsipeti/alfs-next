cmake_minimum_required(VERSION 3.20)
project(alfs-next VERSION 0.1.0 LANGUAGES C CXX)
include(GNUInstallDirs)

# Book parsing is several times slower without optimization; default to an
# optimized build unless the caller chose a build type explicitly.
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE RelWithDebInfo CACHE STRING "Build type" FORCE)
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# --- 0. Toolchain Minimums ---
# The code uses C++20 std::format (GCC 13, Clang 17), and the C shim is C17.
# CI tests GCC 15 and 16 and Clang 21; older compilers within the minimums
# build alfs-next but may warn. Fail here, not in the middle of the build.
set(ALFS_MIN_GCC_VERSION 13)
set(ALFS_MIN_CLANG_VERSION 17)
if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU" AND
   CMAKE_CXX_COMPILER_VERSION VERSION_LESS ALFS_MIN_GCC_VERSION)
    message(FATAL_ERROR
        "alfs-next needs GCC ${ALFS_MIN_GCC_VERSION} or newer (C++20 <format>); "
        "found ${CMAKE_CXX_COMPILER_VERSION} at ${CMAKE_CXX_COMPILER}. "
        "Choose another compiler with -DCMAKE_CXX_COMPILER=... in a new build directory.")
elseif(CMAKE_CXX_COMPILER_ID STREQUAL "Clang" AND
       CMAKE_CXX_COMPILER_VERSION VERSION_LESS ALFS_MIN_CLANG_VERSION)
    message(FATAL_ERROR
        "alfs-next needs Clang ${ALFS_MIN_CLANG_VERSION} or newer (C++20 <format>); "
        "found ${CMAKE_CXX_COMPILER_VERSION} at ${CMAKE_CXX_COMPILER}. "
        "Choose another compiler with -DCMAKE_CXX_COMPILER=... in a new build directory.")
endif()
# A new enough Clang may still use an old libstdc++ without <format>.
include(CheckCXXSourceCompiles)
set(CMAKE_REQUIRED_FLAGS "-std=c++20")
check_cxx_source_compiles([=[
#include <format>
#include <string>
int main()
{
    const std::string text = std::format("{}", 1);
    return text.size() == 1 ? 0 : 1;
}
]=] ALFS_HAVE_STD_FORMAT)
unset(CMAKE_REQUIRED_FLAGS)
if(NOT ALFS_HAVE_STD_FORMAT)
    message(FATAL_ERROR
        "The C++ standard library of ${CMAKE_CXX_COMPILER} has no C++20 std::format. "
        "alfs-next needs libstdc++ 13 (GCC 13) or libc++ 17 or newer.")
endif()

# --- Warnings ---
# alfs-next's own targets (not the bundled third-party code) build with these.
# CI sets ALFS_WARNINGS_AS_ERRORS=ON: a warning then fails the compile, also
# one GCC reports at a system header for code inlined from ours, which a
# search of the log for src/, include/ and tests/ paths would miss.
option(ALFS_WARNINGS_AS_ERRORS "Treat warnings in alfs-next's own code as errors" OFF)
set(ALFS_WARNING_FLAGS -Wall -Wextra -Wpedantic)
if(ALFS_WARNINGS_AS_ERRORS)
    list(APPEND ALFS_WARNING_FLAGS -Werror)
endif()

# --- 0a. Version ---
# tool_version() is generated on every build from the project version and
# `git describe --always --dirty` (tools/version.cmake) into one source file of
# alfs_core; it is rewritten, and recompiled, only when the text changes.
# ALFS_VERSION_FROM_GIT=OFF gives the bare project version (packaging).
option(ALFS_VERSION_FROM_GIT "Add git describe output to the version when built from a checkout" ON)
set(ALFS_GIT_FOR_VERSION "")
if(ALFS_VERSION_FROM_GIT)
    find_package(Git QUIET)
    if(GIT_FOUND)
        set(ALFS_GIT_FOR_VERSION "${GIT_EXECUTABLE}")
    endif()
endif()
set(ALFS_VERSION_SOURCE "${CMAKE_BINARY_DIR}/generated/alfs/Version.cpp")
set(ALFS_VERSION_COMMAND "${CMAKE_COMMAND}"
    "-DSOURCE_DIR=${CMAKE_SOURCE_DIR}"
    "-DTEMPLATE=${CMAKE_SOURCE_DIR}/src/core/Version.cpp.in"
    "-DOUTPUT=${ALFS_VERSION_SOURCE}"
    "-DPROJECT_VERSION=${PROJECT_VERSION}"
    "-DGIT_EXECUTABLE=${ALFS_GIT_FOR_VERSION}"
    -P "${CMAKE_SOURCE_DIR}/tools/version.cmake")
# Once now, so the file exists for IDEs and the first build.
execute_process(COMMAND ${ALFS_VERSION_COMMAND} COMMAND_ERROR_IS_FATAL ANY)
add_custom_target(alfs_version
    COMMAND ${ALFS_VERSION_COMMAND}
    BYPRODUCTS "${ALFS_VERSION_SOURCE}"
    COMMENT "Checking the alfs-next version"
    VERBATIM)

# --- 1. Vendored Dependencies ---
add_subdirectory(third_party/pugixml EXCLUDE_FROM_ALL)

set(FTXUI_BUILD_DOCS OFF CACHE BOOL "" FORCE)
set(FTXUI_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
add_subdirectory(third_party/ftxui EXCLUDE_FROM_ALL)

add_library(nlohmann_json INTERFACE)
target_include_directories(nlohmann_json INTERFACE third_party/json/include)

add_library(tomlplusplus INTERFACE)
target_include_directories(tomlplusplus INTERFACE third_party/tomlplusplus/include)

add_library(CLI11 INTERFACE)
target_include_directories(CLI11 INTERFACE third_party/CLI11/include)

# --- 2. Host System Libraries ---
find_package(OpenSSL REQUIRED)
find_package(CURL REQUIRED)
find_package(Threads REQUIRED)
# libxcrypt: the menu hashes typed passwords with crypt_gensalt_rn()/crypt_r().
find_library(ALFS_CRYPT_LIBRARY NAMES crypt REQUIRED)
find_path(ALFS_CRYPT_INCLUDE_DIR crypt.h REQUIRED)
include(cmake/BundledArchive.cmake)
include(cmake/Bubblewrap.cmake)

# --- 3. Rootless Ownership Recorder ---
# LD_PRELOAD library bound into staged chroot steps; it records chown calls
# that cannot take effect inside a user namespace. Built here so no compiler
# is needed when alfs-builder runs. It sits next to alfs-builder in the build
# tree and in ${CMAKE_INSTALL_LIBEXECDIR}/alfs-next when installed.
add_library(alfs_chown_shim SHARED src/runner/chown_shim.c)
set_target_properties(alfs_chown_shim PROPERTIES
    OUTPUT_NAME alfs_chown_shim
    C_STANDARD 17
    C_STANDARD_REQUIRED ON
    C_EXTENSIONS OFF
    C_VISIBILITY_PRESET hidden
    LIBRARY_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR})
target_compile_options(alfs_chown_shim PRIVATE ${ALFS_WARNING_FLAGS})
target_link_libraries(alfs_chown_shim PRIVATE ${CMAKE_DL_LIBS})

# --- 3a. 32-bit x86 Preload Libraries and Probe ---
# A plan for a 32-bit x86 system (target_arch i686 or i586) built on an x86_64
# host runs its chroot steps as 32-bit programs, which load only 32-bit
# preload libraries: the ownership recorder, and the machine name shim that
# shows an i586 system's steps the machine i586. They go to lib32/ in the
# build tree and in ${CMAKE_INSTALL_LIBEXECDIR}/alfs-next and need a C
# compiler that links 32-bit programs (gcc-multilib on Debian and Ubuntu);
# without one alfs-next still builds and refuses plans for 32-bit systems.
# alfs-ia32-probe, a static 32-bit program without libc, tells whether the
# kernel runs 32-bit programs (IA32 emulation); it needs no 32-bit libraries.
# -fno-sanitize=all: the sanitizer builds of CI put their flags into the
# linker flags of every executable, these checks and the probe included.
set(ALFS_X86_32_PRELOAD OFF)
set(ALFS_IA32_PROBE OFF)
if(CMAKE_SIZEOF_VOID_P EQUAL 8 AND CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64|amd64)$")
    include(CheckCSourceCompiles)
    include(CMakePushCheckState)
    set(ALFS_IA32_PROBE_COMPILE_OPTIONS -m32 -ffreestanding -fno-pie -fno-stack-protector
        -fno-sanitize=all)
    # -static links without PIE (Clang warns that -no-pie would be unused).
    set(ALFS_IA32_PROBE_LINK_OPTIONS -m32 -nostdlib -static -fno-sanitize=all
        -Wl,--entry=alfs_ia32_probe_start)
    cmake_push_check_state(RESET)
    set(CMAKE_REQUIRED_FLAGS "-m32")
    set(CMAKE_REQUIRED_LINK_OPTIONS -m32 -fno-sanitize=all)
    set(CMAKE_REQUIRED_LIBRARIES ${CMAKE_DL_LIBS})
    check_c_source_compiles([=[
#define _GNU_SOURCE
#include <dlfcn.h>
#include <sys/utsname.h>
int main(void)
{
    struct utsname name;
    return dlsym(RTLD_NEXT, "uname") == 0 || uname(&name) != 0;
}
]=] ALFS_C_COMPILER_LINKS_M32)
    cmake_reset_check_state()
    list(JOIN ALFS_IA32_PROBE_COMPILE_OPTIONS " " CMAKE_REQUIRED_FLAGS)
    set(CMAKE_REQUIRED_LINK_OPTIONS ${ALFS_IA32_PROBE_LINK_OPTIONS})
    check_c_source_compiles([=[
void alfs_ia32_probe_start(void);
void alfs_ia32_probe_start(void)
{
    __asm__ volatile("int $0x80" : : "a"(1), "b"(0));
    for (;;)
    {
    }
}
]=] ALFS_C_COMPILER_BUILDS_IA32_PROBE)
    cmake_pop_check_state()
    set(ALFS_X86_32_PRELOAD ${ALFS_C_COMPILER_LINKS_M32})
    set(ALFS_IA32_PROBE ${ALFS_C_COMPILER_BUILDS_IA32_PROBE})
    if(NOT ALFS_X86_32_PRELOAD)
        message(STATUS "The C compiler cannot link 32-bit x86 programs (gcc-multilib): "
                       "alfs-next will refuse plans for i686 and i586 systems.")
    endif()
endif()
if(ALFS_X86_32_PRELOAD)
    foreach(alfs_shim chown uname)
        add_library(alfs_${alfs_shim}_shim32 SHARED src/runner/${alfs_shim}_shim.c)
        set_target_properties(alfs_${alfs_shim}_shim32 PROPERTIES
            OUTPUT_NAME alfs_${alfs_shim}_shim
            C_STANDARD 17
            C_STANDARD_REQUIRED ON
            C_EXTENSIONS OFF
            C_VISIBILITY_PRESET hidden
            LIBRARY_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/lib32)
        # 64-bit file offsets and inode numbers in 32-bit programs too.
        target_compile_definitions(alfs_${alfs_shim}_shim32 PRIVATE _FILE_OFFSET_BITS=64)
        target_compile_options(alfs_${alfs_shim}_shim32 PRIVATE ${ALFS_WARNING_FLAGS} -m32)
        target_link_options(alfs_${alfs_shim}_shim32 PRIVATE -m32)
        target_link_libraries(alfs_${alfs_shim}_shim32 PRIVATE ${CMAKE_DL_LIBS})
    endforeach()
endif()
if(ALFS_IA32_PROBE)
    add_executable(alfs_ia32_probe src/runner/ia32_probe.c)
    set_target_properties(alfs_ia32_probe PROPERTIES
        OUTPUT_NAME alfs-ia32-probe
        C_STANDARD 17
        C_STANDARD_REQUIRED ON
        C_EXTENSIONS OFF
        POSITION_INDEPENDENT_CODE OFF
        RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/libexec/alfs-next)
    target_compile_options(alfs_ia32_probe PRIVATE ${ALFS_WARNING_FLAGS}
        ${ALFS_IA32_PROBE_COMPILE_OPTIONS})
    target_link_options(alfs_ia32_probe PRIVATE ${ALFS_IA32_PROBE_LINK_OPTIONS})
endif()

# --- 4. Engine Libraries ---
# One static library per layer, so the documented direction
# core <- parser <- runner <- tui/cli is enforced by the linker.
add_library(alfs_core STATIC
    src/core/Config.cpp
    src/core/FirmwareSettings.cpp
    src/core/JsonValues.cpp
    src/core/Paths.cpp
    src/core/SafeFile.cpp
    src/core/ConfigSave.cpp
    src/core/ShellText.cpp
    src/core/AsciiText.cpp
    src/core/Subprocess.cpp
    src/core/PackageNode.cpp
    src/core/BuildPlan.cpp
    src/core/OptionalFlagRules.cpp
    src/core/ArchRules.cpp
    src/core/PlaceholderRules.cpp
    src/core/CommandSpec.cpp
    src/core/CommandCatalog.cpp
    src/core/PackageCommandCatalog.cpp
    src/core/CustomCommandCatalog.cpp
    src/core/PlanInputs.cpp
    src/core/Accounts.cpp
    src/core/KernelVersion.cpp
    src/core/UpstreamVersion.cpp
    src/core/CustomSource.cpp
    src/core/CustomRecipe.cpp
    src/core/CustomLock.cpp
    src/core/CustomBuild.cpp
    src/core/CargoVendor.cpp
    src/core/BuildSystemGuess.cpp
    src/core/DependencyScan.cpp
    src/core/DependencyScanReaders.cpp
    src/core/DependencyMatch.cpp
    src/core/TomlText.cpp
    src/core/KernelOptions.cpp
    src/core/CpuPreset.cpp
    ${ALFS_VERSION_SOURCE}
)
add_dependencies(alfs_core alfs_version)
target_include_directories(alfs_core PUBLIC include)
# crypt.h may live outside the default include path (libxcrypt in its own prefix);
# PUBLIC because the tests include it too.
target_include_directories(alfs_core PUBLIC ${ALFS_CRYPT_INCLUDE_DIR})
target_link_libraries(alfs_core
    PUBLIC
        nlohmann_json
        Threads::Threads
    PRIVATE
        tomlplusplus
        OpenSSL::Crypto
        ${ALFS_CRYPT_LIBRARY}
)
target_compile_options(alfs_core PRIVATE ${ALFS_WARNING_FLAGS})
target_compile_definitions(alfs_core PRIVATE
    # Where locate_rules_file() looks for rules/*.toml outside the working directory.
    ALFS_DATA_DIR="${CMAKE_INSTALL_FULL_DATADIR}/alfs-next")
# Programs run from this build tree (alfs-builder, the tests) also find the
# rules in the source tree, wherever the build directory is. An installed
# program never does, so a packaging mistake (rules not installed) shows up;
# OFF also keeps the source and build paths out of the binaries.
option(ALFS_SOURCE_TREE_RULES
    "Let programs run from the build tree read rules/ from the source tree" ON)
if(ALFS_SOURCE_TREE_RULES)
    target_compile_definitions(alfs_core PRIVATE
        ALFS_SOURCE_TREE_DIR="${CMAKE_SOURCE_DIR}"
        ALFS_BINARY_TREE_DIR="${CMAKE_BINARY_DIR}")
endif()

add_library(alfs_parser STATIC
    src/parser/EntityResolver.cpp
    src/parser/EntityResolverStatements.cpp
    src/parser/BookFetcher.cpp
    src/parser/BookRefs.cpp
    src/parser/HostRequirements.cpp
    src/parser/BookLoader.cpp
    src/parser/BookLoaderCommands.cpp
    src/parser/BookLoaderCustom.cpp
    src/parser/BookLoaderDependencies.cpp
    src/parser/BookLoaderFiles.cpp
    src/parser/BookLoaderMaterials.cpp
    src/parser/BookLoaderPackageInfo.cpp
    src/parser/BookLoaderPage.cpp
    src/parser/BookLoaderFactory.cpp
    src/parser/LfsPolicy.cpp
    src/parser/MlfsPolicy.cpp
    src/parser/BlfsPolicy.cpp
    src/parser/GlfsPolicy.cpp
    src/parser/SlfsPolicy.cpp
    src/parser/CustomPolicy.cpp
    src/parser/DependencyResolver.cpp
    src/parser/DependencyResolverCycles.cpp
    src/parser/DependencyResolverOrder.cpp
    src/parser/DependencyResolverSchedule.cpp
    src/parser/DocBookXml.cpp
    src/parser/KernelOptionScreen.cpp
    src/parser/CommandMarkup.cpp
    src/parser/BookArtifactHelpers.cpp
    src/parser/BootstrapSetup.cpp
)
target_link_libraries(alfs_parser
    PUBLIC
        alfs_core
        pugixml::pugixml
    PRIVATE
        tomlplusplus
)
target_compile_options(alfs_parser PRIVATE ${ALFS_WARNING_FLAGS})
# The fallback end of a book's copyright years. string(TIMESTAMP) honors
# SOURCE_DATE_EPOCH, so a reproducible build gets a fixed year (not __DATE__).
string(TIMESTAMP ALFS_BUILD_YEAR "%Y" UTC)
target_compile_definitions(alfs_parser PRIVATE ALFS_BUILD_YEAR="${ALFS_BUILD_YEAR}")

add_library(alfs_runner STATIC
    src/runner/NamespaceJail.cpp
    src/runner/NamespaceJailLauncher.cpp
    src/runner/NamespaceJailProcess.cpp
    src/runner/NamespaceJailPrograms.cpp
    src/runner/Optimization.cpp
    src/runner/BuildStatus.cpp
    src/runner/BuildReport.cpp
    src/runner/ReportJson.cpp
    src/runner/BuildProgress.cpp
    src/runner/EventStream.cpp
    src/runner/JobRunner.cpp
    src/runner/BuildControl.cpp
    src/runner/BuildMonitor.cpp
    src/runner/DetachedProcess.cpp
    src/runner/PackageManifest.cpp
    src/runner/PackageManifestStore.cpp
    src/runner/PackageManifestUninstall.cpp
    src/runner/InstalledDatabase.cpp
    src/runner/PackageUpgrades.cpp
    src/runner/PackageRegistration.cpp
    src/runner/PackageRemoval.cpp
    src/runner/TargetSystem.cpp
    src/runner/OverlayTracking.cpp
    src/runner/OverlayTrackingMerge.cpp
    src/runner/OwnershipMap.cpp
    src/runner/PendingFile.cpp
    src/runner/HostTools.cpp
    src/runner/HostResources.cpp
    src/runner/BuildTreePlacement.cpp
    src/runner/ExecutorBuildTree.cpp
    src/runner/RootfsDeploy.cpp
    src/runner/HttpDownload.cpp
    src/runner/SourceFiles.cpp
    src/runner/SourceFetch.cpp
    src/runner/DownloadProgress.cpp
    src/runner/DownloadContent.cpp
    src/runner/ArchiveIO.cpp
    src/runner/DiskImage.cpp
    src/runner/DiskImageFatReader.cpp
    src/runner/DiskImageFatWriter.cpp
    src/runner/PackageExporter.cpp
    src/runner/SourcePrefetcher.cpp
    src/runner/ImageBuilder.cpp
    src/runner/ImageBuilderLayout.cpp
    src/runner/ImageBuilderInitramfs.cpp
    src/runner/ImageBuilderRootfs.cpp
    src/runner/FirmwareRefs.cpp
    src/runner/KernelFirmware.cpp
    src/runner/KernelFirmwareStaging.cpp
    src/runner/BuildTreeKeeper.cpp
    src/runner/Executor.cpp
    src/runner/ExecutorArtifacts.cpp
    src/runner/BuildTestSwitches.cpp
    src/runner/ExecutorCommands.cpp
    src/runner/ExecutorEvents.cpp
    src/runner/ExecutorExport.cpp
    src/runner/ExecutorInstall.cpp
    src/runner/ExecutorPackageSession.cpp
    src/runner/ExecutorRun.cpp
    src/runner/ExecutorSystemConfig.cpp
    src/runner/ExecutorTarget.cpp
    src/runner/AccountSetup.cpp
    src/runner/KernelRelease.cpp
    src/runner/UpstreamProviders.cpp
    src/runner/UpstreamReleases.cpp
    src/runner/SourceInspection.cpp
)
target_link_libraries(alfs_runner
    PUBLIC
        alfs_parser
    PRIVATE
        tomlplusplus
        OpenSSL::Crypto
        CURL::libcurl
        alfs_archive
)
target_compile_options(alfs_runner PRIVATE ${ALFS_WARNING_FLAGS})
target_compile_definitions(alfs_runner PRIVATE
    ALFS_CHOWN_SHIM_BUILD_PATH="$<TARGET_FILE:alfs_chown_shim>"
    ALFS_CHOWN_SHIM_INSTALL_PATH="${CMAKE_INSTALL_FULL_LIBEXECDIR}/alfs-next/libalfs_chown_shim.so")
add_dependencies(alfs_runner alfs_chown_shim)
if(ALFS_X86_32_PRELOAD)
    target_compile_definitions(alfs_runner PRIVATE
        ALFS_CHOWN_SHIM32_BUILD_PATH="$<TARGET_FILE:alfs_chown_shim32>"
        ALFS_CHOWN_SHIM32_INSTALL_PATH="${CMAKE_INSTALL_FULL_LIBEXECDIR}/alfs-next/lib32/libalfs_chown_shim.so"
        ALFS_UNAME_SHIM32_BUILD_PATH="$<TARGET_FILE:alfs_uname_shim32>"
        ALFS_UNAME_SHIM32_INSTALL_PATH="${CMAKE_INSTALL_FULL_LIBEXECDIR}/alfs-next/lib32/libalfs_uname_shim.so")
    add_dependencies(alfs_runner alfs_chown_shim32 alfs_uname_shim32)
endif()
if(ALFS_IA32_PROBE)
    target_compile_definitions(alfs_runner PRIVATE
        ALFS_IA32_PROBE_BUILD_PATH="$<TARGET_FILE:alfs_ia32_probe>"
        ALFS_IA32_PROBE_INSTALL_PATH="${CMAKE_INSTALL_FULL_LIBEXECDIR}/alfs-next/alfs-ia32-probe")
    add_dependencies(alfs_runner alfs_ia32_probe)
endif()
if(TARGET alfs_bwrap)
    target_compile_definitions(alfs_runner PRIVATE
        ALFS_BWRAP_BUILD_PATH="$<TARGET_FILE:alfs_bwrap>"
        ALFS_BWRAP_INSTALL_PATH="${CMAKE_INSTALL_FULL_LIBEXECDIR}/alfs-next/bwrap")
    add_dependencies(alfs_runner alfs_bwrap)
endif()

# --- 5. Terminal User Interface Library ---
add_library(alfs_tui STATIC
    src/tui/ConfigMenu.cpp
    src/tui/ConfigMenuBrowser.cpp
    src/tui/ConfigMenuEdit.cpp
    src/tui/ConfigMenuPages.cpp
    src/tui/ConfigMenuRevision.cpp
    src/tui/ConfigMenuSave.cpp
    src/tui/ConfigMenuScreen.cpp
    src/tui/ConfigMenuSettings.cpp
    src/tui/ConfigMenuWidgets.cpp
    src/tui/ConfigMenuUsers.cpp
    src/tui/UserSettings.cpp
    src/tui/BuildDashboard.cpp
    src/tui/BuildDashboardRender.cpp
    src/tui/BuildPreflight.cpp
    src/tui/CommandForm.cpp
    src/tui/RunHistory.cpp
    src/tui/LogViewer.cpp
    src/tui/LogViewerView.cpp
    src/tui/SavedDefaults.cpp
    src/tui/Workflow.cpp
    src/tui/CustomPackageInfo.cpp
    src/tui/ScrollWindow.cpp
    src/tui/SummaryView.cpp
    src/tui/CommandsPage.cpp
    src/tui/CommandsPageBuild.cpp
    src/tui/CommandsPageDefaults.cpp
    src/tui/CommandsPageHistory.cpp
    src/tui/CommandsPageHome.cpp
    src/tui/CommandsPagePackages.cpp
    src/tui/CommandsPageRender.cpp
    src/tui/PackageBrowserNavigation.cpp
    src/tui/PackageBrowserState.cpp
    src/tui/ReportViews.cpp
    src/tui/CommandsPageReport.cpp
    src/tui/PlaceholderSettings.cpp
    src/tui/RevisionPicker.cpp
    src/tui/FirmwarePicker.cpp
    src/tui/ConfigMenuFirmware.cpp
    src/tui/ConfigMenuKernelOptions.cpp
    src/tui/KernelOptionList.cpp
    src/tui/ValueSetting.cpp
    src/tui/CpuPresetChoices.cpp
    src/tui/CpuPresetPicker.cpp
    src/tui/ConfigMenuCpuPicker.cpp
)
target_include_directories(alfs_tui PUBLIC include)
target_link_libraries(alfs_tui
    PUBLIC alfs_runner
    PRIVATE ftxui::screen ftxui::dom ftxui::component
)
target_compile_options(alfs_tui PRIVATE ${ALFS_WARNING_FLAGS})

# --- 6. Main CLI Executable ---
add_executable(alfs-builder
    src/main.cpp
    src/cli/AddCommand.cpp
    src/cli/BuildCommand.cpp
    src/cli/CheckCommand.cpp
    src/cli/CommandSupport.cpp
    src/cli/Commands.cpp
    src/cli/CustomAddCommand.cpp
    src/cli/CustomPackageSupport.cpp
    src/cli/CustomUpdateCommand.cpp
    src/cli/DoctorCommand.cpp
    src/cli/FetchCommand.cpp
    src/cli/FilesCommand.cpp
    src/cli/ImageCommand.cpp
    src/cli/InstalledCommand.cpp
    src/cli/KernelOptionsCommand.cpp
    src/cli/MenuCommand.cpp
    src/cli/OwnerCommand.cpp
    src/cli/PackCommand.cpp
    src/cli/DeployCommand.cpp
    src/cli/PlanCommand.cpp
    src/cli/PrefetchCommand.cpp
    src/cli/RemoveCommand.cpp
    src/cli/ReportCommand.cpp
    src/cli/SpecOptions.cpp
    src/cli/StatusCommand.cpp
)
target_link_libraries(alfs-builder PRIVATE alfs_runner alfs_tui CLI11)
target_compile_options(alfs-builder PRIVATE ${ALFS_WARNING_FLAGS})

install(TARGETS alfs-builder RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
install(TARGETS alfs_chown_shim LIBRARY DESTINATION ${CMAKE_INSTALL_LIBEXECDIR}/alfs-next)
if(ALFS_X86_32_PRELOAD)
    install(TARGETS alfs_chown_shim32 alfs_uname_shim32
            LIBRARY DESTINATION ${CMAKE_INSTALL_LIBEXECDIR}/alfs-next/lib32)
endif()
if(ALFS_IA32_PROBE)
    install(TARGETS alfs_ia32_probe RUNTIME DESTINATION ${CMAKE_INSTALL_LIBEXECDIR}/alfs-next)
endif()
install(DIRECTORY rules DESTINATION ${CMAKE_INSTALL_DATADIR}/alfs-next)
install(FILES LICENSE README.md SECURITY.md CONTRIBUTING.md DESTINATION ${CMAKE_INSTALL_DOCDIR})
# README.md links to docs/*.md; keep the relative links working in the installed copy.
install(DIRECTORY docs DESTINATION ${CMAKE_INSTALL_DOCDIR} FILES_MATCHING PATTERN "*.md")

# --- 7. Unit Tests ---
option(BUILD_TESTS "Build unit tests" ON)
if(BUILD_TESTS)
    enable_testing()
    add_subdirectory(tests)
    # test_plan_inputs checks the source-tree rules fallback when it is built in.
    target_compile_definitions(test_plan_inputs PRIVATE
        ALFS_TEST_SOURCE_TREE_RULES=$<BOOL:${ALFS_SOURCE_TREE_RULES}>
        ALFS_TEST_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
endif()
