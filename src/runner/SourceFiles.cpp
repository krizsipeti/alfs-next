#include "alfs/runner/SourceFiles.hpp"

#include <openssl/evp.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <fstream>
#include <iomanip>
#include <memory>
#include <sstream>
#include <stdexcept>
#include <system_error>

#include <unistd.h>

namespace alfs::runner
{
namespace
{
/// @brief Size of the buffer used while hashing.
constexpr std::size_t kHashBufferSize = 32768;

/// @brief Lowercase copy of a string.
std::string lowercase(std::string_view value)
{
    std::string result(value);
    std::ranges::transform(result, result.begin(),
                           [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
    return result;
}

/// @brief Picks the OpenSSL digest of an algorithm name.
/// @throws std::runtime_error For a name other than sha256 and md5.
const EVP_MD *digest_type(std::string_view algorithm)
{
    const std::string name = lowercase(algorithm);
    if (name == "sha256")
        return EVP_sha256();
    if (name == "md5")
        return EVP_md5();
    throw std::runtime_error("Unsupported checksum algorithm '" + std::string(algorithm) + "'.");
}
} // namespace

std::string file_digest(const std::filesystem::path &path, std::string_view algorithm)
{
    const EVP_MD *type = digest_type(algorithm);
    const std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)> context(EVP_MD_CTX_new(),
                                                                          EVP_MD_CTX_free);
    if (!context || EVP_DigestInit_ex(context.get(), type, nullptr) != 1)
        throw std::runtime_error("Unable to initialize checksum for " + path.string() + ".");

    std::ifstream input(path, std::ios::binary);
    if (!input)
        throw std::runtime_error("Unable to read source file for checksum: " + path.string());
    std::array<char, kHashBufferSize> buffer{};
    while (input)
    {
        input.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
        const std::streamsize count = input.gcount();
        if (count > 0 &&
            EVP_DigestUpdate(context.get(), buffer.data(), static_cast<std::size_t>(count)) != 1)
            throw std::runtime_error("Unable to calculate checksum for " + path.string() + ".");
    }
    if (input.bad())
        throw std::runtime_error("Failed while reading source file for checksum: " + path.string());

    std::array<unsigned char, EVP_MAX_MD_SIZE> digest{};
    unsigned int digest_size = 0;
    if (EVP_DigestFinal_ex(context.get(), digest.data(), &digest_size) != 1)
        throw std::runtime_error("Unable to finalize checksum for " + path.string() + ".");
    std::ostringstream hex;
    hex << std::hex << std::setfill('0');
    for (unsigned int index = 0; index < digest_size; ++index)
        hex << std::setw(2) << static_cast<unsigned int>(digest.at(index));
    return hex.str();
}

bool is_safe_source_filename(std::string_view filename)
{
    return !filename.empty() && filename != "." && filename.find("..") == std::string_view::npos &&
           filename.find('/') == std::string_view::npos &&
           filename.find('\\') == std::string_view::npos &&
           filename.find('\0') == std::string_view::npos;
}

std::string source_file_problem(const ArtifactGroup &group, const std::filesystem::path &path)
{
    std::error_code size_error;
    const auto size = std::filesystem::file_size(path, size_error);
    if (size_error)
        return "cannot read its size: " + size_error.message();
    if (size == 0)
        return "the file is empty (0 bytes)";
    for (const core::SourceArtifact *artifact : group)
    {
        if (artifact->checksum.empty())
            continue;
        const std::string actual = file_digest(path, artifact->hash_algo);
        if (actual != lowercase(artifact->checksum))
            return "checksum mismatch: expected " + artifact->checksum + ", got " + actual;
    }
    return {};
}

std::string unverified_source_warning(std::string_view filename, const ArtifactGroup &group,
                                      std::string_view served_url)
{
    if (std::ranges::any_of(group, [](const core::SourceArtifact *artifact)
                            { return !artifact->checksum.empty(); }))
        return {};
    std::string warning = "No checksum is recorded for " + std::string(filename) +
                          ", so only that it is not empty was checked";
    for (const std::string_view scheme : {"http://", "ftp://"})
        if (served_url.starts_with(scheme))
            warning += "; it came unencrypted from " + std::string(served_url);
    return warning;
}

void add_artifact_groups(const std::vector<core::SourceArtifact> &artifacts, ArtifactGroups &groups)
{
    for (const core::SourceArtifact &artifact : artifacts)
    {
        if (!artifact.filename.empty())
            groups[artifact.filename].push_back(&artifact);
    }
}

std::string group_url(const ArtifactGroup &group)
{
    const auto source = std::ranges::find_if(group, [](const core::SourceArtifact *artifact)
                                             { return !artifact->url.empty(); });
    return source == group.end() ? std::string() : (*source)->url;
}

std::filesystem::path unique_sibling_path(const std::filesystem::path &destination,
                                          std::string_view tag)
{
    static std::atomic_size_t sequence{0};
    return destination.string() + "." + std::string(tag) + "-" +
           std::to_string(static_cast<long long>(getpid())) + "-" +
           std::to_string(sequence.fetch_add(1, std::memory_order_relaxed));
}

void copy_file_atomically(const std::filesystem::path &source,
                          const std::filesystem::path &destination)
{
    const std::filesystem::path temporary = unique_sibling_path(destination, "tmp");
    std::error_code error;
    const bool copied = std::filesystem::copy_file(source, temporary, error);
    if (!copied || error)
    {
        const std::string reason = error ? error.message() : "the copy did not complete";
        std::error_code ignored;
        std::filesystem::remove(temporary, ignored);
        throw std::runtime_error("Unable to copy " + source.string() + " to " + temporary.string() +
                                 ": " + reason);
    }
    std::filesystem::rename(temporary, destination, error);
    if (error)
    {
        std::error_code ignored;
        std::filesystem::remove(temporary, ignored);
        throw std::runtime_error("Unable to atomically replace " + destination.string() + ": " +
                                 error.message());
    }
}
} // namespace alfs::runner
