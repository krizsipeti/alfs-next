#include "alfs/core/PlanInputs.hpp"

#include "alfs/core/CustomRecipe.hpp"
#include "alfs/core/KernelVersion.hpp"
#include "alfs/core/Paths.hpp"

#include <openssl/evp.h>

#include <algorithm>
#include <array>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iterator>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace alfs::core
{

namespace
{
/// @brief Computes a SHA-256 digest.
/// @param data Bytes to hash.
/// @return Lowercase hexadecimal digest.
/// @throws std::runtime_error If OpenSSL cannot calculate the digest.
std::string sha256_hex(std::string_view data)
{
    std::array<unsigned char, EVP_MAX_MD_SIZE> digest{};
    unsigned int digest_size = 0;
    if (EVP_Digest(data.data(), data.size(), digest.data(), &digest_size, EVP_sha256(), nullptr) !=
        1)
    {
        throw std::runtime_error("Cannot calculate a SHA-256 digest");
    }
    std::ostringstream hex;
    for (unsigned int index = 0; index < digest_size; ++index)
    {
        hex << std::hex << std::setw(2) << std::setfill('0') << static_cast<int>(digest.at(index));
    }
    return hex.str();
}

/// @brief Reads a whole file.
/// @param path File to read.
/// @return Content, or empty when the file cannot be read.
/// @throws None.
std::string read_file(const std::filesystem::path &path)
{
    std::ifstream input(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
}

/// @brief Reads a whole file that must be readable.
/// @param path File to read.
/// @param what What the file is, for the message.
/// @return Content.
/// @throws std::runtime_error If the file cannot be read.
std::string read_file_or_throw(const std::filesystem::path &path, const std::string &what)
{
    std::ifstream input(path, std::ios::binary);
    if (!input)
        throw std::runtime_error(what + " cannot be read: " + path.string());
    std::string content{std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
    if (input.bad())
        throw std::runtime_error(what + " cannot be read: " + path.string());
    return content;
}

/// @brief Lists the book revision changes between a plan and the checkouts.
/// @param recorded Revisions stored in the plan.
/// @param current Revisions of the checkouts now.
/// @param reasons Receives one line per changed book.
/// @throws None.
void compare_book_revisions(const std::map<std::string, std::string> &recorded,
                            const std::map<std::string, std::string> &current,
                            std::vector<std::string> &reasons)
{
    for (const auto &[book, revision] : current)
    {
        const auto found = recorded.find(book);
        if (found == recorded.end())
        {
            reasons.push_back(book + " book was fetched after the plan was made");
        }
        else if (found->second != revision)
        {
            reasons.push_back(book + " book moved from " + found->second.substr(0, 12) + " to " +
                              revision.substr(0, 12));
        }
    }
    for (const auto &[book, revision] : recorded)
    {
        if (!current.contains(book))
        {
            reasons.push_back(book + " book checkout is gone");
        }
    }
}

/// @brief Lists the `.xml` and `.ent` files below an overlay directory, sorted.
///
/// @details Subdirectories that may not be opened are skipped
/// (`skip_permission_denied`), as the book loader skips them; any other error
/// names the path it happened at.
///
/// @param directory Existing overlay directory.
/// @return Paths of the pages and entity files.
/// @throws std::runtime_error If the directory or one of its entries cannot be read.
std::vector<std::filesystem::path> overlay_files(const std::filesystem::path &directory)
{
    namespace fs = std::filesystem;
    std::vector<fs::path> files;
    std::error_code error;
    fs::recursive_directory_iterator entry(directory, fs::directory_options::skip_permission_denied,
                                           error);
    fs::path last = directory;
    for (; !error && entry != fs::recursive_directory_iterator(); entry.increment(error))
    {
        last = entry->path();
        const fs::path extension = last.extension();
        if ((extension == ".xml" || extension == ".ent") && entry->is_regular_file(error))
            files.push_back(last);
        if (error)
            break;
    }
    if (error)
        throw std::runtime_error("Unable to read BLFS overlay entry " + last.string() + ": " +
                                 error.message());
    std::ranges::sort(files);
    return files;
}

/// @brief Lists the pages and entity files of a BLFS overlay with their contents.
///
/// @param directory Overlay directory; a missing one contributes only its name.
/// @return Text that changes when a page or entity file changes.
/// @throws std::runtime_error If a directory entry or a file cannot be read; the
///         message names its path.
std::string overlay_text(const std::string &directory)
{
    std::string text = "\n# blfs_overlay " + directory + "\n";
    std::error_code error;
    if (!std::filesystem::is_directory(directory, error))
        return text;
    for (const std::filesystem::path &file : overlay_files(directory))
    {
        std::ifstream input(file, std::ios::binary);
        if (!input)
            throw std::runtime_error("Unable to read BLFS overlay file " + file.string() + ".");
        text += "## " + file.lexically_relative(directory).generic_string() + "\n";
        text.append(std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>());
    }
    return text;
}

#ifdef ALFS_SOURCE_TREE_DIR
/// @brief Tells whether a program lies in the CMake build tree it was built in.
///
/// @details Only such a program, `build/alfs-builder` or a test, may read the
/// rules from the source tree: an installed copy must find the installed ones,
/// so a package that lacks them fails instead of reading a stale checkout.
///
/// @param executable Resolved path of the running program (`/proc/self/exe`).
/// @return True when @p executable is below `ALFS_BINARY_TREE_DIR`.
/// @throws std::bad_alloc If memory runs out.
bool runs_from_build_tree(const std::filesystem::path &executable)
{
    std::error_code error;
    const std::filesystem::path build_tree =
        std::filesystem::weakly_canonical(std::filesystem::path(ALFS_BINARY_TREE_DIR), error);
    return !error && is_same_or_below(executable, build_tree);
}
#endif

/// @brief Lists where a shipped rules file or directory may be, in lookup order.
///
/// @param path Path as given, such as `rules/cycle_breakers.toml`.
/// @return @p path itself; for a relative path then `<bin>/../<path>`,
///         `<bin>/../share/alfs-next/<path>`, the installed data directory, and, for a program
///         run from its build tree, the source tree.
/// @throws std::bad_alloc If memory runs out.
std::vector<std::filesystem::path> rules_candidates(const std::string &path)
{
    const std::filesystem::path given(path);
    std::vector<std::filesystem::path> candidates = {given};
    if (!given.is_relative())
        return candidates;
    std::error_code error;
    const std::filesystem::path executable = std::filesystem::read_symlink("/proc/self/exe", error);
    if (!error)
    {
        const std::filesystem::path prefix = executable.parent_path() / "..";
        candidates.push_back(prefix / given);
        candidates.push_back(prefix / "share" / "alfs-next" / given);
    }
#ifdef ALFS_DATA_DIR
    candidates.push_back(std::filesystem::path(ALFS_DATA_DIR) / given);
#endif
#ifdef ALFS_SOURCE_TREE_DIR
    if (!error && runs_from_build_tree(executable))
        candidates.push_back(std::filesystem::path(ALFS_SOURCE_TREE_DIR) / given);
#endif
    return candidates;
}

/// @brief The custom part of the plan configuration hash: the recipes and their lock.
/// @param config Configuration whose `[books].custom_file` is hashed.
/// @return The text hashed for the custom packages; empty without a custom file.
/// @throws std::runtime_error If the custom file or its lock exists but cannot be read.
///
/// @details A missing custom file contributes only its header line, exactly as the
/// hashing did before the file and its lock were hashed separately, so a plan made
/// when the file was already missing keeps its hash; `plan` itself fails on a missing
/// file when it reads the recipes. A path that exists but is not a regular file (a
/// directory, say) is an error rather than silently hashing as empty.
std::string custom_input_text(const DistroConfig &config)
{
    if (config.custom_file.empty())
        return {};
    std::string text = "\n# custom_file\n";
    std::error_code error;
    if (std::filesystem::exists(config.custom_file, error))
    {
        if (!std::filesystem::is_regular_file(config.custom_file, error))
            throw std::runtime_error("the custom packages file cannot be read: " +
                                     config.custom_file);
        text += read_file_or_throw(config.custom_file, "the custom packages file");
    }
    // A new release from `custom-update` changes the plan without a change of the recipes.
    // Without a lock the text stays as before, so existing plans keep their hash.
    const std::filesystem::path lock = custom_lock_path(config.custom_file);
    error.clear();
    if (std::filesystem::exists(lock, error))
    {
        if (!std::filesystem::is_regular_file(lock, error))
            throw std::runtime_error("the custom packages lock cannot be read: " + lock.string());
        text += "\n# custom_lock\n" + read_file_or_throw(lock, "the custom packages lock");
    }
    return text;
}
} // namespace

std::string plan_custom_hash(const DistroConfig &config)
{
    return sha256_hex(custom_input_text(config));
}

std::string plan_distro_hash(const DistroConfig &config)
{
    DistroConfig without_custom = config;
    without_custom.custom_file.clear();
    return plan_config_hash(without_custom);
}

std::string plan_config_hash(const DistroConfig &config)
{
    DistroConfig relevant = config;
    const DistroConfig defaults;
    relevant.image_output = defaults.image_output;
    relevant.image_format = defaults.image_format;
    relevant.image_boot_mode = defaults.image_boot_mode;
    relevant.image_size = defaults.image_size;
    relevant.image_esp_size_mb = defaults.image_esp_size_mb;
    relevant.image_generate_initramfs = defaults.image_generate_initramfs;
    relevant.image_kernel_cmdline = defaults.image_kernel_cmdline;
    // Accounts are applied by `build`; the plan only sees the user names (the
    // <username> default) and whether sudo is wanted (a plan warning).
    relevant.accounts.root_password_hash.clear();
    for (UserAccount &user : relevant.accounts.users)
    {
        UserAccount kept;
        kept.name = user.name;
        kept.sudo = user.sudo;
        user = std::move(kept);
    }
    std::string text = relevant.to_toml();
    text += custom_input_text(config);
    for (const std::string &overlay : config.blfs_overlay)
        text += overlay_text(overlay);
    if (config.kernel_version != "book")
    {
        // A new resolution of "latest" changes the plan without a change of distro.toml.
        if (const std::optional<KernelLock> lock = matching_kernel_lock(config))
        {
            text += "\n# kernel\n" + lock->version + " " + lock->url + " " + lock->sha256;
        }
    }
    return sha256_hex(text);
}

std::string locate_rules_file(const std::string &path)
{
    for (const std::filesystem::path &candidate : rules_candidates(path))
    {
        std::error_code error;
        if (std::filesystem::is_regular_file(candidate, error))
            return std::filesystem::absolute(candidate).lexically_normal().string();
    }
    return path;
}

std::string locate_rules_directory(const std::string &path)
{
    for (const std::filesystem::path &candidate : rules_candidates(path))
    {
        std::error_code error;
        if (std::filesystem::is_directory(candidate, error))
            return std::filesystem::absolute(candidate).lexically_normal().string();
    }
    return path;
}

std::string require_rules_file(const std::string &path)
{
    std::string located = locate_rules_file(path);
    std::error_code error;
    if (!std::filesystem::is_regular_file(located, error))
        throw std::runtime_error("Rules file " + path +
                                 " not found in the working directory or the alfs-next "
                                 "installation; give its path with --rules");
    return located;
}

std::string plan_rules_hash(const std::vector<std::filesystem::path> &rule_files)
{
    std::string text;
    for (const std::filesystem::path &file : rule_files)
    {
        const std::string content = read_file(file);
        text += file.string() + '\n' + std::to_string(content.size()) + '\n' + content;
    }
    return sha256_hex(text);
}

PlanFreshness check_plan_freshness(const std::filesystem::path &plan_dir,
                                   const DistroConfig &config,
                                   const std::map<std::string, std::string> &book_revisions)
{
    PlanFreshness freshness;
    if (!std::filesystem::exists(plan_dir / "manifest.json"))
    {
        return freshness;
    }
    try
    {
        const BuildPlan plan = load_build_plan(plan_dir);
        freshness.node_count = plan.execution_order.size();
        freshness.estimated_sbu = plan.total_estimated_sbu();
        freshness.estimated_disk_mb = plan.total_estimated_disk_mb();
        freshness.warnings = plan.warnings;
        if (plan.config_hash.empty() && plan.distro_hash.empty())
        {
            freshness.state = PlanState::Untracked;
            return freshness;
        }
        // Each current hash is computed once, so every reason below describes the
        // same snapshot of the inputs. A plan that recorded the distro and custom
        // hashes separately names each change. Anything else (an older plan that
        // hashed the custom packages into config_hash, or a manifest missing one
        // of the separate hashes) falls back to config_hash, which every plan
        // writer records: a custom-only change is then stale with the combined
        // wording instead of passing as fresh.
        const bool has_separate = !plan.distro_hash.empty() && !plan.custom_hash.empty();
        const bool custom_differs =
            !plan.custom_hash.empty() && plan.custom_hash != plan_custom_hash(config);
        if (has_separate)
        {
            if (plan.distro_hash != plan_distro_hash(config))
                freshness.reasons.emplace_back("distro.toml changed");
            if (custom_differs)
                freshness.reasons.emplace_back("the custom packages changed");
        }
        else if (!plan.config_hash.empty())
        {
            if (plan.config_hash != plan_config_hash(config))
            {
                if (custom_differs)
                    freshness.reasons.emplace_back("distro.toml or the custom packages changed");
                else
                    freshness.reasons.emplace_back("distro.toml changed");
            }
        }
        else if (plan.distro_hash != plan_distro_hash(config))
        {
            freshness.reasons.emplace_back("distro.toml changed");
        }
        const std::vector<std::filesystem::path> rule_files(plan.rule_files.begin(),
                                                            plan.rule_files.end());
        if (plan.rules_hash != plan_rules_hash(rule_files))
        {
            freshness.reasons.emplace_back("rule files changed");
        }
        compare_book_revisions(plan.book_revisions, book_revisions, freshness.reasons);
        freshness.state = freshness.reasons.empty() ? PlanState::Fresh : PlanState::Stale;
    }
    catch (const std::exception &error)
    {
        freshness.state = PlanState::Unreadable;
        freshness.reasons.emplace_back(error.what());
    }
    return freshness;
}

std::string plan_state_name(PlanState state)
{
    switch (state)
    {
    case PlanState::Missing:
        return "missing";
    case PlanState::Unreadable:
        return "unreadable";
    case PlanState::Untracked:
        return "unknown";
    case PlanState::Fresh:
        return "fresh";
    default:
        return "stale";
    }
}

} // namespace alfs::core
