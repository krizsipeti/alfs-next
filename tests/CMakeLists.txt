# Tests check with alfs::test::require() (TestSupport.hpp), which works in every
# build type. Keep assert() active in optimized (NDEBUG) builds anyway: header-only
# libraries the tests use, such as nlohmann::json (JSON_ASSERT), check with it.
add_compile_options(-UNDEBUG)
# The same warnings as the code under test. Tests build fixtures with partial
# designated initializers ({.name = "pkr"}), so missing fields are intended.
add_compile_options(${ALFS_WARNING_FLAGS} -Wno-missing-field-initializers)

add_executable(test_resolver test_resolver.cpp)
target_link_libraries(test_resolver PRIVATE alfs_runner)
add_test(NAME DependencyResolverTest COMMAND test_resolver)

add_executable(test_config test_config.cpp)
target_link_libraries(test_config PRIVATE alfs_runner)
target_compile_definitions(test_config PRIVATE ALFS_SOURCE_DIR="${PROJECT_SOURCE_DIR}")
add_test(NAME ConfigTest COMMAND test_config)

add_executable(test_book_refs test_book_refs.cpp)
target_link_libraries(test_book_refs PRIVATE alfs_runner)
add_test(NAME BookRefsTest COMMAND test_book_refs)

add_executable(test_book_order test_book_order.cpp)
target_link_libraries(test_book_order PRIVATE alfs_runner)
add_test(NAME BookOrderTest COMMAND test_book_order)

add_executable(test_cleanup_pages test_cleanup_pages.cpp)
target_link_libraries(test_cleanup_pages PRIVATE alfs_runner)
add_test(NAME CleanupPagesTest COMMAND test_cleanup_pages)

add_executable(test_command_markup test_command_markup.cpp)
target_link_libraries(test_command_markup PRIVATE alfs_runner)
add_test(NAME CommandMarkupTest COMMAND test_command_markup)

add_executable(test_host_requirements test_host_requirements.cpp)
target_link_libraries(test_host_requirements PRIVATE alfs_runner)
target_compile_definitions(test_host_requirements PRIVATE ALFS_BUILDER_PATH="$<TARGET_FILE:alfs-builder>")
add_test(NAME HostRequirementsTest COMMAND test_host_requirements)

add_executable(test_bootstrap test_bootstrap.cpp)
target_link_libraries(test_bootstrap PRIVATE alfs_runner)
add_test(NAME BookBootstrapTest COMMAND test_bootstrap)

add_executable(test_source_downloads test_source_downloads.cpp)
target_link_libraries(test_source_downloads PRIVATE alfs_runner)
add_test(NAME SourceDownloadTest COMMAND test_source_downloads)

add_executable(test_source_trees test_source_trees.cpp)
target_link_libraries(test_source_trees PRIVATE alfs_runner)
add_test(NAME SourceTreeTest COMMAND test_source_trees)

add_executable(test_package_environment test_package_environment.cpp)
target_link_libraries(test_package_environment PRIVATE alfs_runner)
add_test(NAME PackageEnvironmentTest COMMAND test_package_environment)

add_executable(test_system_config test_system_config.cpp)
target_link_libraries(test_system_config PRIVATE alfs_runner)
add_test(NAME SystemConfigTest COMMAND test_system_config)

add_executable(test_http_download test_http_download.cpp)
target_link_libraries(test_http_download PRIVATE alfs_runner)
add_test(NAME HttpDownloadTest COMMAND test_http_download)

add_executable(test_source_fetch test_source_fetch.cpp)
target_link_libraries(test_source_fetch PRIVATE alfs_runner)
add_test(NAME SourceFetchTest COMMAND test_source_fetch)

add_executable(test_source_files test_source_files.cpp)
target_link_libraries(test_source_files PRIVATE alfs_runner)
add_test(NAME SourceFilesTest COMMAND test_source_files)

add_executable(test_artifact test_artifact.cpp)
target_link_libraries(test_artifact PRIVATE alfs_runner)
add_test(NAME ArtifactExportTest COMMAND test_artifact)

add_executable(test_resume test_resume.cpp)
target_link_libraries(test_resume PRIVATE alfs_runner)
add_test(NAME BuildResumeTest COMMAND test_resume)

add_executable(test_status test_status.cpp)
target_link_libraries(test_status PRIVATE alfs_runner)
add_test(NAME BuildStatusTest COMMAND test_status)

add_executable(test_report test_report.cpp)
target_link_libraries(test_report PRIVATE alfs_runner)
add_test(NAME BuildReportTest COMMAND test_report)

add_executable(test_progress test_progress.cpp)
target_link_libraries(test_progress PRIVATE alfs_runner)
add_test(NAME BuildProgressTest COMMAND test_progress)

# Connects to abstract UNIX sockets from inside the sandboxes of test_sandbox,
# which copies it into a chroot: built without the sanitizer runtimes that the
# sanitizer builds of CI would link into every executable.
add_executable(abstract_socket_probe abstract_socket_probe.cpp)
target_compile_options(abstract_socket_probe PRIVATE -fno-sanitize=all)
target_link_options(abstract_socket_probe PRIVATE -fno-sanitize=all)

add_executable(test_sandbox test_sandbox.cpp)
target_link_libraries(test_sandbox PRIVATE alfs_runner)
target_compile_definitions(test_sandbox PRIVATE
    ALFS_ABSTRACT_SOCKET_PROBE_PATH="$<TARGET_FILE:abstract_socket_probe>")
add_dependencies(test_sandbox abstract_socket_probe)
add_test(NAME SandboxContainmentTest COMMAND test_sandbox)

add_executable(test_tui_state test_tui_state.cpp)
target_link_libraries(test_tui_state PRIVATE alfs_tui)
add_test(NAME TuiPackageStateTest COMMAND test_tui_state)

add_executable(test_value_setting test_value_setting.cpp)
target_link_libraries(test_value_setting PRIVATE alfs_tui)
add_test(NAME TuiValueSettingTest COMMAND test_value_setting)

add_executable(test_cpu_preset_picker test_cpu_preset_picker.cpp)
target_link_libraries(test_cpu_preset_picker PRIVATE alfs_tui)
add_test(NAME TuiCpuPresetPickerTest COMMAND test_cpu_preset_picker)

add_executable(test_manifest test_manifest.cpp)
target_link_libraries(test_manifest PRIVATE alfs_runner)
target_compile_definitions(test_manifest PRIVATE ALFS_BUILDER_PATH="$<TARGET_FILE:alfs-builder>")
add_test(NAME PackageManifestTest COMMAND test_manifest)

add_executable(test_package_export test_package_export.cpp)
target_link_libraries(test_package_export PRIVATE alfs_runner)
target_compile_definitions(test_package_export PRIVATE ALFS_BUILDER_PATH="$<TARGET_FILE:alfs-builder>")
add_test(NAME PackageExportTest COMMAND test_package_export)

add_executable(test_prefetch test_prefetch.cpp)
target_link_libraries(test_prefetch PRIVATE alfs_runner)
target_compile_definitions(test_prefetch PRIVATE ALFS_BUILDER_PATH="$<TARGET_FILE:alfs-builder>")
add_test(NAME SourcePrefetcherTest COMMAND test_prefetch)

add_executable(test_package_removal test_package_removal.cpp)
target_link_libraries(test_package_removal PRIVATE alfs_runner)
add_test(NAME PackageRemovalTest COMMAND test_package_removal)

add_executable(test_installed_db test_installed_db.cpp)
target_link_libraries(test_installed_db PRIVATE alfs_runner)
target_compile_definitions(test_installed_db PRIVATE
    ALFS_BUILDER_PATH="$<TARGET_FILE:alfs-builder>"
    ALFS_SOURCE_DIR="${PROJECT_SOURCE_DIR}")
add_dependencies(test_installed_db alfs-builder)
add_test(NAME InstalledDatabaseTest COMMAND test_installed_db)

add_executable(test_image test_image.cpp)
target_link_libraries(test_image PRIVATE alfs_runner)
target_compile_definitions(test_image PRIVATE ALFS_BUILDER_PATH="$<TARGET_FILE:alfs-builder>")
add_dependencies(test_image alfs-builder)
add_test(NAME ImageBuilderTest COMMAND test_image)

add_executable(test_optional_flags test_optional_flags.cpp)
target_link_libraries(test_optional_flags PRIVATE alfs_runner)
target_compile_definitions(test_optional_flags PRIVATE ALFS_SOURCE_DIR="${PROJECT_SOURCE_DIR}")
add_test(NAME OptionalFlagsTest COMMAND test_optional_flags)

add_executable(test_arch_rules test_arch_rules.cpp)
target_link_libraries(test_arch_rules PRIVATE alfs_runner)
target_compile_definitions(test_arch_rules PRIVATE ALFS_SOURCE_DIR="${PROJECT_SOURCE_DIR}")
add_test(NAME ArchRulesTest COMMAND test_arch_rules)

add_executable(test_kernel_firmware test_kernel_firmware.cpp)
target_link_libraries(test_kernel_firmware PRIVATE alfs_runner)
add_test(NAME KernelFirmwareTest COMMAND test_kernel_firmware)

add_executable(test_overlay_tracking test_overlay_tracking.cpp)
target_link_libraries(test_overlay_tracking PRIVATE alfs_runner)
add_test(NAME OverlayTrackingTest COMMAND test_overlay_tracking)

add_executable(test_ownership_map test_ownership_map.cpp)
target_link_libraries(test_ownership_map PRIVATE alfs_runner)
add_test(NAME OwnershipMapTest COMMAND test_ownership_map)

add_executable(test_host_tools test_host_tools.cpp)
target_link_libraries(test_host_tools PRIVATE alfs_runner)
add_test(NAME HostToolsTest COMMAND test_host_tools)

add_executable(test_host_resources test_host_resources.cpp)
target_link_libraries(test_host_resources PRIVATE alfs_runner)
add_test(NAME HostResourcesTest COMMAND test_host_resources)

add_executable(test_build_tree_placement test_build_tree_placement.cpp)
target_link_libraries(test_build_tree_placement PRIVATE alfs_runner)
add_test(NAME BuildTreePlacementTest COMMAND test_build_tree_placement)

add_executable(test_rootfs_deploy test_rootfs_deploy.cpp)
target_link_libraries(test_rootfs_deploy PRIVATE alfs_runner)
target_compile_definitions(test_rootfs_deploy PRIVATE ALFS_BUILDER_PATH="$<TARGET_FILE:alfs-builder>")
add_dependencies(test_rootfs_deploy alfs-builder)
add_test(NAME RootfsDeployTest COMMAND test_rootfs_deploy)

add_executable(test_archive_io test_archive_io.cpp)
target_link_libraries(test_archive_io PRIVATE alfs_runner alfs_archive)
# Wrapping libarchive's read filter registrations lets the test play a system
# libarchive built without zlib, libbz2, liblzma or libzstd, whose filters
# return ARCHIVE_WARN and decode with an external program.
foreach(filter gzip bzip2 xz lzma lzip zstd compress)
    target_link_options(test_archive_io PRIVATE
        "LINKER:--wrap=archive_read_support_filter_${filter}")
endforeach()
add_test(NAME ArchiveIOTest COMMAND test_archive_io)

add_executable(test_disk_image test_disk_image.cpp)
target_link_libraries(test_disk_image PRIVATE alfs_runner)
add_test(NAME DiskImageTest COMMAND test_disk_image)

add_executable(test_chown_shim test_chown_shim.cpp)
target_link_libraries(test_chown_shim PRIVATE ${CMAKE_DL_LIBS})
target_compile_definitions(test_chown_shim PRIVATE
    ALFS_CHOWN_SHIM_PATH="$<TARGET_FILE:alfs_chown_shim>")
add_dependencies(test_chown_shim alfs_chown_shim)
add_test(NAME ChownShimTest COMMAND test_chown_shim)

# 32-bit x86 builds: a fake Bubblewrap for the sandbox arguments, then real
# sandboxes (--real-sandbox) with the 32-bit preload libraries.
add_executable(test_ia32_builds test_ia32_builds.cpp)
target_link_libraries(test_ia32_builds PRIVATE alfs_runner)
add_test(NAME Ia32BuildTest COMMAND test_ia32_builds)
add_test(NAME Ia32SandboxTest COMMAND test_ia32_builds --real-sandbox)

add_executable(test_command_spec test_command_spec.cpp)
target_link_libraries(test_command_spec PRIVATE alfs_tui)
target_compile_definitions(test_command_spec PRIVATE ALFS_BUILDER_PATH="$<TARGET_FILE:alfs-builder>")
add_test(NAME CommandSpecTest COMMAND test_command_spec)

add_executable(test_job_runner test_job_runner.cpp)
target_link_libraries(test_job_runner PRIVATE alfs_runner)
target_compile_definitions(test_job_runner PRIVATE ALFS_BUILDER_PATH="$<TARGET_FILE:alfs-builder>")
add_test(NAME JobRunnerTest COMMAND test_job_runner)

add_executable(test_plan_inputs test_plan_inputs.cpp)
target_link_libraries(test_plan_inputs PRIVATE alfs_runner)
add_test(NAME PlanInputsTest COMMAND test_plan_inputs)

add_executable(test_cpu_presets test_cpu_presets.cpp)
target_link_libraries(test_cpu_presets PRIVATE alfs_runner)
target_compile_definitions(test_cpu_presets PRIVATE ALFS_BUILDER_PATH="$<TARGET_FILE:alfs-builder>"
                                                    ALFS_TEST_C_COMPILER="${CMAKE_C_COMPILER}")
add_test(NAME CpuPresetTest COMMAND test_cpu_presets)

add_executable(test_build_monitor test_build_monitor.cpp)
target_link_libraries(test_build_monitor PRIVATE alfs_tui)
target_compile_definitions(test_build_monitor PRIVATE ALFS_BUILDER_PATH="$<TARGET_FILE:alfs-builder>")
add_dependencies(test_build_monitor alfs-builder)
add_test(NAME BuildMonitorTest COMMAND test_build_monitor)

add_executable(test_report_views test_report_views.cpp)
target_link_libraries(test_report_views PRIVATE alfs_tui)
target_compile_definitions(test_report_views PRIVATE ALFS_BUILDER_PATH="$<TARGET_FILE:alfs-builder>")
add_dependencies(test_report_views alfs-builder)
add_test(NAME ReportViewsTest COMMAND test_report_views)

add_executable(test_output_commands test_output_commands.cpp)
target_link_libraries(test_output_commands PRIVATE alfs_tui)
target_compile_definitions(test_output_commands PRIVATE ALFS_BUILDER_PATH="$<TARGET_FILE:alfs-builder>")
add_dependencies(test_output_commands alfs-builder)
add_test(NAME OutputCommandsTest COMMAND test_output_commands)

add_executable(test_package_commands test_package_commands.cpp)
target_link_libraries(test_package_commands PRIVATE alfs_tui)
target_compile_definitions(test_package_commands PRIVATE ALFS_BUILDER_PATH="$<TARGET_FILE:alfs-builder>")
add_dependencies(test_package_commands alfs-builder)
add_test(NAME PackageCommandsTest COMMAND test_package_commands)

add_executable(test_menu_layout test_menu_layout.cpp)
target_link_libraries(test_menu_layout PRIVATE alfs_tui)
add_test(NAME MenuLayoutTest COMMAND test_menu_layout)

add_executable(test_run_history test_run_history.cpp)
target_link_libraries(test_run_history PRIVATE alfs_tui)
add_test(NAME RunHistoryTest COMMAND test_run_history)

add_executable(test_saved_defaults test_saved_defaults.cpp)
target_link_libraries(test_saved_defaults PRIVATE alfs_tui)
add_test(NAME SavedDefaultsTest COMMAND test_saved_defaults)

add_executable(test_workflow test_workflow.cpp)
target_link_libraries(test_workflow PRIVATE alfs_tui)
add_test(NAME WorkflowTest COMMAND test_workflow)

add_executable(test_accounts test_accounts.cpp)
target_link_libraries(test_accounts PRIVATE alfs_runner alfs_tui ${ALFS_CRYPT_LIBRARY})
target_compile_definitions(test_accounts PRIVATE ALFS_SOURCE_DIR="${PROJECT_SOURCE_DIR}")
add_test(NAME AccountsTest COMMAND test_accounts)

add_executable(test_kernel_version test_kernel_version.cpp)
target_link_libraries(test_kernel_version PRIVATE alfs_runner)
add_test(NAME KernelVersionTest COMMAND test_kernel_version)

add_executable(test_kernel_options test_kernel_options.cpp)
target_link_libraries(test_kernel_options PRIVATE alfs_tui)
target_compile_definitions(test_kernel_options PRIVATE ALFS_BUILDER_PATH="$<TARGET_FILE:alfs-builder>")
add_test(NAME KernelOptionsTest COMMAND test_kernel_options)

add_executable(test_blfs_overlay test_blfs_overlay.cpp)
target_link_libraries(test_blfs_overlay PRIVATE alfs_runner)
add_test(NAME BlfsOverlayTest COMMAND test_blfs_overlay)

add_executable(test_upstream_version test_upstream_version.cpp)
target_link_libraries(test_upstream_version PRIVATE alfs_core)
add_test(NAME UpstreamVersionTest COMMAND test_upstream_version)

add_executable(test_custom_packages test_custom_packages.cpp)
target_link_libraries(test_custom_packages PRIVATE alfs_runner)
add_test(NAME CustomPackagesTest COMMAND test_custom_packages)

add_executable(test_custom_build test_custom_build.cpp)
target_link_libraries(test_custom_build PRIVATE alfs_core)
add_test(NAME CustomBuildTest COMMAND test_custom_build)

add_executable(test_cargo_vendor test_cargo_vendor.cpp)
target_link_libraries(test_cargo_vendor PRIVATE alfs_runner)
add_test(NAME CargoVendorTest COMMAND test_cargo_vendor)

add_executable(test_dependency_scan test_dependency_scan.cpp)
target_link_libraries(test_dependency_scan PRIVATE alfs_core)
target_compile_definitions(test_dependency_scan PRIVATE ALFS_SOURCE_DIR="${PROJECT_SOURCE_DIR}")
add_test(NAME DependencyScanTest COMMAND test_dependency_scan)

add_executable(test_upstream_releases test_upstream_releases.cpp)
target_link_libraries(test_upstream_releases PRIVATE alfs_runner)
target_compile_definitions(test_upstream_releases PRIVATE ALFS_BUILDER_PATH="$<TARGET_FILE:alfs-builder>")
add_test(NAME UpstreamReleasesTest COMMAND test_upstream_releases)

add_executable(test_custom_add test_custom_add.cpp)
target_link_libraries(test_custom_add PRIVATE alfs_runner)
target_compile_definitions(test_custom_add PRIVATE
    ALFS_BUILDER_PATH="$<TARGET_FILE:alfs-builder>"
    ALFS_SOURCE_DIR="${PROJECT_SOURCE_DIR}")
add_test(NAME CustomAddTest COMMAND test_custom_add)

add_executable(test_plan_golden test_plan_golden.cpp)
target_link_libraries(test_plan_golden PRIVATE alfs_core)
target_compile_definitions(test_plan_golden PRIVATE
    ALFS_BUILDER_PATH="$<TARGET_FILE:alfs-builder>"
    ALFS_SOURCE_DIR="${PROJECT_SOURCE_DIR}")
add_test(NAME PlanGoldenTest COMMAND test_plan_golden)

add_executable(test_log_viewer test_log_viewer.cpp)
target_link_libraries(test_log_viewer PRIVATE alfs_tui)
add_test(NAME LogViewerTest COMMAND test_log_viewer)

add_executable(test_subprocess test_subprocess.cpp)
target_link_libraries(test_subprocess PRIVATE alfs_runner)
add_test(NAME SubprocessTest COMMAND test_subprocess)

add_executable(test_shell_text test_shell_text.cpp)
target_link_libraries(test_shell_text PRIVATE alfs_runner)
add_test(NAME ShellTextTest COMMAND test_shell_text)

add_executable(test_core_values test_core_values.cpp)
target_link_libraries(test_core_values PRIVATE alfs_core)
add_test(NAME CoreValuesTest COMMAND test_core_values)

add_executable(test_safe_file test_safe_file.cpp)
target_link_libraries(test_safe_file PRIVATE alfs_runner)
add_test(NAME SafeFileTest COMMAND test_safe_file)

# A test that runs alfs-builder must never run a stale one: every target that
# compiles in its path depends on it, including tests added later.
get_property(alfs_test_targets DIRECTORY PROPERTY BUILDSYSTEM_TARGETS)
foreach(alfs_test_target IN LISTS alfs_test_targets)
    get_target_property(alfs_test_definitions ${alfs_test_target} COMPILE_DEFINITIONS)
    if(alfs_test_definitions AND alfs_test_definitions MATCHES "ALFS_BUILDER_PATH=")
        add_dependencies(${alfs_test_target} alfs-builder)
    endif()
endforeach()

# Every test: a hung namespace or child process fails after a bounded time
# (naming the test) instead of running into the CI job's limit, and exit code
# 77 (alfs::test::kSkipExitCode) reports a test that cannot run here as
# skipped. Tests that start Bubblewrap sandboxes carry the "sandbox" label
# (`ctest -LE sandbox` runs the rest on hosts without user namespaces).
set(alfs_sandbox_tests
    AccountsTest ArtifactExportTest BuildMonitorTest HostRequirementsTest Ia32SandboxTest
    InstalledDatabaseTest PackageManifestTest OptionalFlagsTest OverlayTrackingTest
    PackageExportTest PackageRemovalTest BuildReportTest BuildResumeTest SandboxContainmentTest
    SourceDownloadTest SourceTreeTest PackageEnvironmentTest SystemConfigTest)
get_property(alfs_tests DIRECTORY PROPERTY TESTS)
foreach(alfs_test IN LISTS alfs_tests)
    set(alfs_test_label unit)
    if(alfs_test IN_LIST alfs_sandbox_tests)
        set(alfs_test_label sandbox)
    endif()
    set_tests_properties(${alfs_test} PROPERTIES TIMEOUT 300 SKIP_RETURN_CODE 77
                                                 LABELS ${alfs_test_label})
endforeach()
