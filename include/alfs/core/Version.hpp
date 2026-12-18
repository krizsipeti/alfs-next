#pragma once

#include <string_view>

namespace alfs::core
{

/// @brief Returns the version of alfs-next this program was built as.
///
/// @details The text is the `project()` version of `CMakeLists.txt`, followed
/// by `git describe --always --dirty` in parentheses when the program was
/// built from a Git checkout of alfs-next (`0.1.0 (b419849-dirty)`), or the
/// bare project version otherwise. It is generated at build time (see
/// `tools/version.cmake`) into a single source file, so a new commit
/// recompiles only that file. `--version` prints it, and the `started` event
/// and the rootfs archive's `ALFS-BUILD.json` record it.
///
/// @return Version text; never empty.
/// @throws None.
[[nodiscard]] std::string_view tool_version() noexcept;

} // namespace alfs::core
