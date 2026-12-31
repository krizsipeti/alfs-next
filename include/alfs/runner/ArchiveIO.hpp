#pragma once
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace alfs::runner
{
/// @brief Extracts a tar archive (any compression libarchive reads) into a directory.
///
/// @details Replaces `tar -xf`: compression is detected from the data
/// (gzip, bzip2, xz, lzma, zstd, ...) and decoded only by libarchive's
/// built-in filters, never by an external program, so an archive in a
/// compression the linked libarchive was built without is refused. Members
/// with absolute paths or ".." components and members that would be written
/// through a symlink are refused. Owners are not restored; modes follow the
/// umask like an unprivileged `tar -xf`.
///
/// @param archive Archive file.
/// @param destination Existing directory receiving the members.
/// @throws std::runtime_error If the archive cannot be read, is in a compression
///         without built-in support, or a member is unsafe.
void extract_archive(const std::filesystem::path &archive,
                     const std::filesystem::path &destination);

/// @brief Tells whether a source file name names an archive: one the build
///        extracts itself and whose download must carry an archive signature.
///
/// @details The suffixes are `.tar.xz`, `.txz`, `.tar.gz`, `.tgz`, `.tar.bz2`,
/// `.tar.zst`, `.tar.lz`, `.tar`, and `.zip`, in any case: extract_archive()
/// detects the compression from the data, never from the name, so
/// `GCC-14.2.0.TAR.XZ` is extracted like `gcc-14.2.0.tar.xz`. The same names
/// are held to a signature by check_downloaded_content().
///
/// @param filename Artifact file name.
/// @return True when the name ends in one of the suffixes.
/// @throws None.
[[nodiscard]] bool is_archive_filename(std::string_view filename);

/// @brief Removes the archive suffix from a source file name.
///
/// @details The suffix is the one is_archive_filename() matches, in any case:
/// an archive without a single top directory is extracted into a directory of
/// this name, which must never be the archive's own name. A name that is only a
/// suffix has an empty stem (see is_bare_archive_suffix()), and
/// is_safe_source_filename() refuses it, so no build takes the sources
/// directory itself for a source tree.
///
/// @param filename Artifact file name, such as `docbook-xml-4.5.zip`.
/// @return The name without its archive suffix (`docbook-xml-4.5`), or @p filename
///         unchanged when it has none.
/// @throws std::bad_alloc If the result cannot be stored.
[[nodiscard]] std::string archive_stem(std::string_view filename);

/// @brief Tells whether a source file name is an archive suffix and nothing else,
///        such as `.zip`, `.ZIP`, or `.tar.gz`.
///
/// @details The suffixes are the canonical list of core::is_bare_archive_suffix()
/// (the is_archive_filename() suffixes plus `.tbz2` and `.tar.lzma`), so every
/// layer refuses the same bare names. For the is_archive_filename() suffixes the
/// archive_stem() is empty, so the directory an archive without a single top
/// directory is extracted into would be the sources directory itself.
/// core::is_safe_source_filename() refuses the name.
///
/// @param filename Artifact file name.
/// @return True when the whole name is one of those suffixes, in any case.
/// @throws None.
[[nodiscard]] bool is_bare_archive_suffix(std::string_view filename);

/// @brief Calls @p consume with the content of a file in chunks.
///
/// @details Files the owner cannot read (mode without u+r, as rootless
/// builds create) are opened by granting owner-read temporarily; the
/// original mode is always restored.
///
/// @param path Regular file (symlinks are not followed).
/// @param consume Receives (data, size) for each chunk.
/// @throws std::runtime_error If the file cannot be opened or read.
void read_file_chunks(const std::filesystem::path &path,
                      const std::function<void(const char *, std::size_t)> &consume);

/// @brief Owner and names recorded for one archive member.
struct ArchiveEntryOwner
{
    std::uint64_t uid = 0;
    std::uint64_t gid = 0;
    /// @brief User name, empty for numeric only.
    std::string uname;
    /// @brief Group name, empty for numeric only.
    std::string gname;
};

/// @brief Compression of a written archive.
enum class ArchiveCompression
{
    None,
    Gzip,
    Bzip2,
    Xz,
    Zstd
};

/// @brief Writes POSIX (pax) tar archives with libarchive.
///
/// @details Replaces `tar --format=posix --xattrs -c ... | zstd`: entries
/// keep their type, mode, times, extended attributes, and hard links
/// (detected among the added entries), while the owner always comes from
/// the caller, so rootless trees get their recorded ownership directly.
/// The archive is written to a temporary sibling and renamed into place by
/// close(); an unclosed writer removes it.
class TarWriter
{
public:
    /// @brief Starts an archive.
    /// @param output Final archive path.
    /// @param compression Compression filter.
    /// @throws std::runtime_error If the archive cannot be created.
    TarWriter(const std::filesystem::path &output, ArchiveCompression compression);
    ~TarWriter();
    TarWriter(const TarWriter &) = delete;
    TarWriter &operator=(const TarWriter &) = delete;
    TarWriter(TarWriter &&) = delete;
    TarWriter &operator=(TarWriter &&) = delete;

    /// @brief Adds one file, directory, symlink, or special file (not recursive).
    /// @param source Path on disk (symlinks are archived as symlinks).
    /// @param name Member name, such as "./usr/bin/foo".
    /// @param owner Owner and names to record.
    /// @param mode Permission bits to record instead of the on-disk ones.
    /// @throws std::runtime_error If the entry cannot be read or written.
    void add_path(const std::filesystem::path &source, const std::string &name,
                  const ArchiveEntryOwner &owner, std::optional<std::uint32_t> mode = std::nullopt);

    /// @brief Adds a regular file with the given content.
    /// @param name Member name.
    /// @param data File content.
    /// @param mode Permission bits.
    /// @param owner Owner and names to record.
    /// @throws std::runtime_error If the entry cannot be written.
    void add_data(const std::string &name, std::string_view data, std::uint32_t mode = 0644,
                  const ArchiveEntryOwner &owner = {});

    /// @brief Adds a directory tree, parents before children, names sorted.
    /// @param root Directory on disk.
    /// @param prefix Member name of @p root ("." for "./usr/...").
    /// @param skip Returns true for in-root paths ("/sources") to leave out,
    ///        including everything below them.
    /// @param owner_of Returns the owner of an in-root path ("/" for the root).
    /// @throws std::runtime_error If an entry cannot be read or written.
    void add_tree(const std::filesystem::path &root, const std::string &prefix,
                  const std::function<bool(const std::string &)> &skip,
                  const std::function<ArchiveEntryOwner(const std::string &)> &owner_of);

    /// @brief Finishes the archive and moves it to its final path.
    /// @throws std::runtime_error If finishing or renaming fails.
    void close();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

/// @brief Metadata of one archive member, as `tar -tv` shows it.
struct ArchiveMemberInfo
{
    std::string name;
    /// @brief 'f' file, 'd' directory, 'l' symlink, 'h' hard link, 'o' other.
    char type = 'f';
    std::uint32_t mode = 0;
    std::uint64_t uid = 0;
    std::uint64_t gid = 0;
    std::string uname;
    std::string gname;
    std::uint64_t size = 0;
    /// @brief Symlink or hard-link target.
    std::string link;
};

/// @brief Lists the members of an archive (any supported compression).
/// @param archive Archive file.
/// @return Members in archive order.
/// @throws std::runtime_error If the archive cannot be read.
[[nodiscard]] std::vector<ArchiveMemberInfo> list_archive(const std::filesystem::path &archive);

/// @brief Finds the one directory every member of an archive lies in.
///
/// @details Leading `./` is ignored, and so are members that only name the
/// archive root (`./`). A member directly at the top (a file, or a second top
/// directory) means the archive has no single top directory, as
/// `docbook-xml-4.5.zip` has (DTD files next to an `ent/` directory).
///
/// @param members Members as `list_archive` returns them.
/// @return The top directory's name, or no value.
/// @throws None.
[[nodiscard]] std::optional<std::string>
single_top_directory(const std::vector<ArchiveMemberInfo> &members);

/// @brief Reads the content of one regular member.
/// @param archive Archive file.
/// @param name Member name as listed ("./usr/bin/foo").
/// @return Content, or no value when the member does not exist.
/// @throws std::runtime_error If the archive cannot be read.
[[nodiscard]] std::optional<std::string> read_archive_member(const std::filesystem::path &archive,
                                                             std::string_view name);

/// @brief Reads the content of several regular members in one pass over an archive.
/// @param archive Archive file.
/// @param names Member names as listed.
/// @return Content by member name; a name the archive does not hold is left out.
/// @throws std::runtime_error If the archive cannot be read.
[[nodiscard]] std::map<std::string, std::string>
read_archive_members(const std::filesystem::path &archive, const std::set<std::string> &names);

/// @brief Decompresses a single compressed stream (zstd, gzip, xz, ...).
/// @param input Compressed file.
/// @return Decompressed content.
/// @throws std::runtime_error If the data cannot be decompressed.
[[nodiscard]] std::string decompress_file(const std::filesystem::path &input);

/// @brief Describes the linked libarchive and its compression libraries.
/// @return For example "libarchive 3.8.11 zlib/1.3.1 liblzma/5.8.5 bz2lib/1.0.8 libzstd/1.5.7".
/// @throws None.
[[nodiscard]] std::string archive_library_version();

/// @brief Lists the compressions alfs-next needs that the linked libarchive lacks.
/// @return Missing names among gzip, bzip2, xz, and zstd (empty when complete).
/// @throws None.
[[nodiscard]] std::vector<std::string> missing_archive_filters();

/// @brief Compresses a file with zstd (replaces `zstd -q -f in -o out`).
/// @param input File to compress.
/// @param output Compressed file (replaced).
/// @throws std::runtime_error If reading or writing fails.
void compress_file_zstd(const std::filesystem::path &input, const std::filesystem::path &output);
/// @brief Opens a regular file for reading, even a 0000 or 0111 one the caller owns.
/// @details A rootless build owns every staged file, but cannot read
/// `/etc/shadow` (0000) or a 4111 `sudo`. Owner read is then granted, the
/// file opened, and the exact mode (set-user-ID and set-group-ID included)
/// restored. Symbolic links are never followed.
/// @param path File to open.
/// @return Open read-only descriptor with close-on-exec; the caller closes it.
/// @throws std::runtime_error If the file cannot be opened.
[[nodiscard]] int open_owned_file_for_reading(const std::filesystem::path &path);

} // namespace alfs::runner
