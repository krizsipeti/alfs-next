#pragma once

#include "alfs/core/PackageNode.hpp"

#include <string>
#include <string_view>

namespace alfs::parser::book_artifact_helpers
{
/// @brief Normalizes a source/package label for artifact matching.
/// @param text Label to normalize.
/// @return Lowercase alphanumeric-only label.
[[nodiscard]] std::string normalize_name(std::string_view text);

/// @brief Trims ASCII whitespace from both ends of text.
/// @param text Text to trim.
/// @return Trimmed copy.
[[nodiscard]] std::string trim_text(std::string_view text);

/// @brief Address of the current Mozilla CA list that `make-ca -g` downloads.
inline constexpr std::string_view kCertdataUrl =
    "https://hg-edge.mozilla.org/projects/nss/raw-file/tip/lib/ckfw/builtins/certdata.txt";

/// @brief Lets make-ca build its certificate stores without network access.
///
/// @details The book runs `make-ca -g`, which downloads `certdata.txt` from
/// Mozilla inside the build. Build steps run without network, so the file
/// becomes a source artifact of the page instead (downloaded and cached by
/// the executor and `prefetch`, like the tarball), and `-g` becomes
/// `-C /sources/certdata.txt`. Other pages are left unchanged.
///
/// @param node Loaded package node.
/// @return True when a command was rewritten.
/// @throws None.
bool stage_make_ca_certdata(core::PackageNode &node);

} // namespace alfs::parser::book_artifact_helpers
