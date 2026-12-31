#include "alfs/runner/ArchiveIO.hpp"

#include "alfs/core/AsciiText.hpp"
#include "alfs/core/ErrnoText.hpp"

#include <archive.h>
#include <archive_entry.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <ctime>
#include <format>
#include <fstream>
#include <map>
#include <ranges>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace alfs::runner
{
namespace
{
/// @brief Builds an error message from a libarchive handle.
std::string archive_error(struct archive *handle, const std::string &what)
{
    const char *message = handle != nullptr ? archive_error_string(handle) : nullptr;
    return what + ": " + (message != nullptr ? message : "unknown libarchive error");
}

/// @brief Rejects absolute member names and ".." components.
bool is_safe_member_name(std::string_view name)
{
    if (name.empty() || name.front() == '/')
        return false;
    std::size_t start = 0;
    while (start <= name.size())
    {
        std::size_t end = name.find('/', start);
        if (end == std::string_view::npos)
            end = name.size();
        if (name.substr(start, end - start) == "..")
            return false;
        start = end + 1;
    }
    return true;
}

/// @brief Owns a file descriptor.
struct FileDescriptor
{
    int fd = -1;
    FileDescriptor() = default;
    /// @brief Takes ownership of a descriptor.
    /// @param descriptor Open descriptor, or -1.
    /// @throws None.
    explicit FileDescriptor(int descriptor)
        : fd(descriptor)
    {
    }
    FileDescriptor(const FileDescriptor &) = delete;
    FileDescriptor &operator=(const FileDescriptor &) = delete;
    FileDescriptor(FileDescriptor &&) = delete;
    FileDescriptor &operator=(FileDescriptor &&) = delete;
    ~FileDescriptor()
    {
        if (fd >= 0)
            ::close(fd);
    }
};

/// @brief A compression filter that source archives may use.
struct SourceFilter
{
    /// @brief Name, as libarchive and `doctor` call it.
    std::string_view name;
    /// @brief libarchive's call that registers the filter on a reader.
    int (*enable)(struct archive *reader);
    /// @brief First bytes of a stream in this compression; empty for lzma, which has none.
    std::string_view magic;
};

/// @brief The compression filters the books' sources use.
///
/// @details Archives are read on the host, outside the sandbox, so the
/// reader accepts no more than it needs: `archive_read_support_filter_all`
/// would also accept lrzip, grzip, lzop and lz4, which libarchive decodes by
/// running an external host program on the downloaded bytes.
constexpr std::array<SourceFilter, 7> kSourceFilters = {{
    {.name = "gzip", .enable = archive_read_support_filter_gzip, .magic = "\x1f\x8b"},
    {.name = "bzip2", .enable = archive_read_support_filter_bzip2, .magic = "BZh"},
    {.name = "xz",
     .enable = archive_read_support_filter_xz,
     .magic = {"\xfd\x37\x7a\x58\x5a\x00", 6}},
    {.name = "lzma", .enable = archive_read_support_filter_lzma, .magic = {}},
    {.name = "lzip", .enable = archive_read_support_filter_lzip, .magic = "LZIP"},
    {.name = "zstd", .enable = archive_read_support_filter_zstd, .magic = "\x28\xb5\x2f\xfd"},
    {.name = "compress", .enable = archive_read_support_filter_compress, .magic = "\x1f\x9d"},
}};

/// @brief Tells whether the linked libarchive decodes a filter in-process.
///
/// @details The filter is registered on a scratch reader that is never
/// opened. Only ARCHIVE_OK counts: without the library for it, libarchive
/// still registers the filter but returns ARCHIVE_WARN and decodes by running
/// an external program (`zstd -d` for zstd), and ARCHIVE_FATAL means the
/// filter could not be registered at all.
///
/// @param filter Filter to try.
/// @return True when the filter is built in.
/// @throws std::runtime_error If no scratch reader can be allocated.
bool is_built_in(const SourceFilter &filter)
{
    const std::unique_ptr<struct archive, decltype(&archive_read_free)> scratch(archive_read_new(),
                                                                                archive_read_free);
    if (!scratch)
        throw std::runtime_error("Unable to allocate a libarchive reader.");
    return filter.enable(scratch.get()) == ARCHIVE_OK;
}

/// @brief Tells whether a stream starts like an lzma-alone (`.lzma`) stream.
///
/// @details lzma-alone has no magic number. Like libarchive's lzma bidder,
/// this looks for a properties byte of at most 224 followed by a power-of-two
/// dictionary size from 4 KiB to 128 MiB, as XZ Utils and the LZMA SDK write.
///
/// @param head First bytes of the stream.
/// @return True when the stream looks like lzma-alone.
/// @throws None.
bool starts_like_lzma(std::string_view head)
{
    if (head.size() < 5 || static_cast<unsigned char>(head[0]) > 224)
        return false;
    std::uint32_t dictionary = 0;
    for (std::size_t index = 4; index > 0; --index)
        dictionary = (dictionary << 8U) | static_cast<unsigned char>(head[index]);
    return std::has_single_bit(dictionary) && dictionary >= (1U << 12U) &&
           dictionary <= (1U << 27U);
}

/// @brief Reads the first bytes of a file, enough to recognize its compression.
/// @param path File to read.
/// @return Up to 16 bytes; fewer when the file is shorter, none when it cannot be read.
/// @throws None.
std::string read_head(const std::filesystem::path &path)
{
    std::array<char, 16> buffer{};
    std::ifstream input(path, std::ios::binary);
    input.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
    return {buffer.data(), static_cast<std::size_t>(input.gcount())};
}

/// @brief Enables the built-in source filters for reading a file.
///
/// @details A filter the linked libarchive cannot decode in-process (see
/// is_built_in) is never registered on @p reader, so no external program can
/// be started on the data; this only happens with a system libarchive
/// (`-DALFS_BUNDLED_ARCHIVE=OFF`) built without zlib, libbz2, liblzma or
/// libzstd. A file in such a compression is refused here, naming the missing
/// support, instead of failing later as an unrecognized format (or, read as
/// raw data, coming back still compressed).
///
/// @param reader Reader to configure.
/// @param path File the reader will open.
/// @throws std::runtime_error If @p path is in a compression the linked
///         libarchive lacks built-in support for, or a built-in filter cannot
///         be registered.
void enable_source_filters(struct archive *reader, const std::filesystem::path &path)
{
    std::vector<const SourceFilter *> missing;
    for (const SourceFilter &filter : kSourceFilters)
    {
        if (!is_built_in(filter))
            missing.push_back(&filter);
        else if (filter.enable(reader) != ARCHIVE_OK)
            throw std::runtime_error(archive_error(
                reader, "Unable to enable the " + std::string(filter.name) + " filter"));
    }
    if (missing.empty())
        return;
    const std::string head = read_head(path);
    for (const SourceFilter *filter : missing)
        if (filter->magic.empty() ? starts_like_lzma(head) : head.starts_with(filter->magic))
            throw std::runtime_error(std::format(
                "Unable to read {}: it is {}-compressed, and the linked libarchive lacks built-in "
                "{} support (alfs-next never runs an external decompressor); rebuild with "
                "-DALFS_BUNDLED_ARCHIVE=ON",
                path.string(), filter->name, filter->name));
}

/// @brief Enables the archive formats the books' sources use: tar and zip.
///
/// @details Not `archive_read_support_format_all`: the 7-Zip, RAR, CAB, LHA,
/// ISO 9660, XAR, WARC and mtree parsers would only widen what untrusted
/// downloads can reach on the host.
///
/// @param reader Reader to configure.
/// @throws std::runtime_error If libarchive cannot register a format.
void enable_source_formats(struct archive *reader)
{
    if (archive_read_support_format_tar(reader) != ARCHIVE_OK ||
        archive_read_support_format_zip(reader) != ARCHIVE_OK)
        throw std::runtime_error(archive_error(reader, "Unable to enable the tar and zip formats"));
}

/// @brief Copies extracted member data from the reader to the disk writer.
void copy_member_data(struct archive *reader, struct archive *writer, const std::string &name)
{
    const void *block = nullptr;
    size_t size = 0;
    la_int64_t offset = 0;
    for (;;)
    {
        const int status = archive_read_data_block(reader, &block, &size, &offset);
        if (status == ARCHIVE_EOF)
            return;
        if (status < ARCHIVE_WARN)
            throw std::runtime_error(archive_error(reader, "Unable to read " + name));
        if (archive_write_data_block(writer, block, size, offset) < ARCHIVE_WARN)
            throw std::runtime_error(archive_error(writer, "Unable to write " + name));
    }
}

/// @brief Endings of source archive names, in lowercase (see is_archive_filename()).
///
/// @details Tar in each compression of the books' sources, the short forms
/// `.txz` and `.tgz`, and zip. No suffix ends with another, so at most one
/// matches a name.
constexpr std::array<std::string_view, 9> kArchiveSuffixes = {
    ".tar.xz", ".txz", ".tar.gz", ".tgz", ".tar.bz2", ".tar.zst", ".tar.lz", ".tar", ".zip"};

/// @brief Endings a file name may not consist of alone, in lowercase.
///
/// @details The canonical suffix list of core::is_bare_archive_suffix() (see
/// core::UpstreamVersion): kArchiveSuffixes plus `.tbz2` and `.tar.lzma`, which
/// is_archive_filename() deliberately does not treat as archives alfs-next extracts
/// by name. Keeping the bare list identical here means a bare `.tbz2` or `.tar.lzma`
/// is refused as a source file name by every layer, recipe check included.
constexpr std::array<std::string_view, 11> kBareArchiveSuffixes = {
    ".tar.xz", ".tar.zst", ".tar.bz2", ".tar.lz", ".tar.lzma", ".txz",
    ".tbz2",   ".tar.gz",  ".tgz",     ".zip",    ".tar"};

/// @brief Measures the source archive suffix that ends a file name, ignoring case.
///
/// @param filename Artifact file name.
/// @return Length of the matching kArchiveSuffixes entry, or 0 when none ends the name.
/// @throws None.
std::size_t archive_suffix_size(std::string_view filename)
{
    const auto ends_filename = [filename](std::string_view suffix)
    {
        return filename.size() >= suffix.size() &&
               std::ranges::equal(
                   filename.substr(filename.size() - suffix.size()), suffix,
                   [](char name_character, char suffix_character)
                   { return core::ascii_lower_char(name_character) == suffix_character; });
    };
    const auto *const suffix = std::ranges::find_if(kArchiveSuffixes, ends_filename);
    return suffix == kArchiveSuffixes.end() ? 0 : suffix->size();
}

/// @brief Tells whether a name is one bare archive suffix (see kBareArchiveSuffixes).
///
/// @param filename Artifact file name.
/// @return True when the whole name is one bare suffix, in any case.
/// @throws None.
bool is_bare_suffix_name(std::string_view filename)
{
    return std::ranges::any_of(
        kBareArchiveSuffixes,
        [filename](std::string_view suffix)
        {
            return filename.size() == suffix.size() &&
                   std::ranges::equal(
                       filename, suffix, [](char name_character, char suffix_character)
                       { return core::ascii_lower_char(name_character) == suffix_character; });
        });
}
} // namespace

int open_owned_file_for_reading(const std::filesystem::path &path)
{
    int fd = ::open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd >= 0)
        return fd;
    const int open_error = errno;
    struct stat info{};
    if ((open_error != EACCES && open_error != EPERM) || ::lstat(path.c_str(), &info) != 0 ||
        !S_ISREG(info.st_mode) || info.st_uid != ::geteuid())
        throw std::runtime_error("Unable to read " + path.string() + ": " +
                                 core::errno_text(open_error));
    const mode_t original = info.st_mode & 07777;
    if (::chmod(path.c_str(), original | S_IRUSR) != 0)
        throw std::runtime_error("Unable to read " + path.string() + ": " +
                                 core::errno_text(errno));
    fd = ::open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    const int retry_error = errno;
    // Restore the exact mode, set-user-ID and set-group-ID bits included.
    const int restore = ::chmod(path.c_str(), original);
    if (fd < 0)
        throw std::runtime_error("Unable to read " + path.string() + ": " +
                                 core::errno_text(retry_error));
    if (restore != 0)
    {
        ::close(fd);
        throw std::runtime_error("Unable to restore the mode of " + path.string());
    }
    return fd;
}

void extract_archive(const std::filesystem::path &archive, const std::filesystem::path &destination)
{
    const std::unique_ptr<struct archive, decltype(&archive_read_free)> reader(archive_read_new(),
                                                                               archive_read_free);
    const std::unique_ptr<struct archive, decltype(&archive_write_free)> writer(
        archive_write_disk_new(), archive_write_free);
    if (!reader || !writer)
        throw std::runtime_error("Unable to allocate libarchive handles.");
    enable_source_filters(reader.get(), archive);
    enable_source_formats(reader.get());
    archive_write_disk_set_options(writer.get(), ARCHIVE_EXTRACT_TIME |
                                                     ARCHIVE_EXTRACT_SECURE_SYMLINKS |
                                                     ARCHIVE_EXTRACT_SECURE_NODOTDOT);
    if (archive_read_open_filename(reader.get(), archive.c_str(), 1 << 16) != ARCHIVE_OK)
        throw std::runtime_error(archive_error(reader.get(), "Unable to open " + archive.string()));

    const std::filesystem::path base = std::filesystem::absolute(destination).lexically_normal();
    for (;;)
    {
        struct archive_entry *entry = nullptr;
        const int status = archive_read_next_header(reader.get(), &entry);
        if (status == ARCHIVE_EOF)
            break;
        if (status < ARCHIVE_WARN)
            throw std::runtime_error(
                archive_error(reader.get(), "Unable to read " + archive.string()));
        const char *raw_name = archive_entry_pathname(entry);
        const std::string name = raw_name != nullptr ? raw_name : "";
        if (!is_safe_member_name(name))
            throw std::runtime_error("Unsafe member '" + name + "' in " + archive.string());
        archive_entry_copy_pathname(entry, (base / name).c_str());
        if (const char *link = archive_entry_hardlink(entry); link != nullptr)
        {
            if (!is_safe_member_name(link))
                throw std::runtime_error("Unsafe hard link '" + std::string(link) + "' in " +
                                         archive.string());
            archive_entry_copy_hardlink(entry, (base / link).c_str());
        }
        if (archive_write_header(writer.get(), entry) < ARCHIVE_WARN)
            throw std::runtime_error(archive_error(writer.get(), "Unable to extract " + name));
        // A streamed entry (pax/zip without a size) still has data to copy.
        if (archive_entry_size(entry) > 0 || archive_entry_size_is_set(entry) == 0)
            copy_member_data(reader.get(), writer.get(), name);
        if (archive_write_finish_entry(writer.get()) < ARCHIVE_WARN)
            throw std::runtime_error(archive_error(writer.get(), "Unable to finish " + name));
    }
    if (archive_write_close(writer.get()) < ARCHIVE_WARN)
        throw std::runtime_error(
            archive_error(writer.get(), "Unable to finish extracting " + archive.string()));
}

bool is_archive_filename(std::string_view filename)
{
    return archive_suffix_size(filename) != 0;
}

std::string archive_stem(std::string_view filename)
{
    return std::string(filename.substr(0, filename.size() - archive_suffix_size(filename)));
}

bool is_bare_archive_suffix(std::string_view filename)
{
    return !filename.empty() && is_bare_suffix_name(filename);
}

void read_file_chunks(const std::filesystem::path &path,
                      const std::function<void(const char *, std::size_t)> &consume)
{
    const FileDescriptor file{open_owned_file_for_reading(path)};
    std::vector<char> buffer(1 << 16);
    for (;;)
    {
        const ssize_t count = ::read(file.fd, buffer.data(), buffer.size());
        if (count == 0)
            return;
        if (count < 0)
        {
            if (errno == EINTR)
                continue;
            throw std::runtime_error("Unable to read " + path.string() + ": " +
                                     core::errno_text(errno));
        }
        consume(buffer.data(), static_cast<std::size_t>(count));
    }
}

struct TarWriter::Impl
{
    struct archive *writer = nullptr;
    struct archive *disk = nullptr;
    struct archive_entry_linkresolver *links = nullptr;
    std::filesystem::path output;
    std::filesystem::path temporary;
    bool closed = false;

    Impl() = default;
    Impl(const Impl &) = delete;
    Impl &operator=(const Impl &) = delete;
    Impl(Impl &&) = delete;
    Impl &operator=(Impl &&) = delete;
    ~Impl()
    {
        if (links != nullptr)
            archive_entry_linkresolver_free(links);
        if (disk != nullptr)
            archive_read_free(disk);
        if (writer != nullptr)
            archive_write_free(writer);
        if (!closed)
        {
            std::error_code error;
            std::filesystem::remove(temporary, error);
        }
    }

    /// @brief Applies the caller's owner to an entry.
    static void apply_owner(struct archive_entry *entry, const ArchiveEntryOwner &owner)
    {
        archive_entry_set_uid(entry, static_cast<la_int64_t>(owner.uid));
        archive_entry_set_gid(entry, static_cast<la_int64_t>(owner.gid));
        archive_entry_copy_uname(entry, owner.uname.empty() ? nullptr : owner.uname.c_str());
        archive_entry_copy_gname(entry, owner.gname.empty() ? nullptr : owner.gname.c_str());
    }

    /// @brief Writes a header (resolving hard links) and the data of a regular file.
    ///
    /// @details The data is read with pread() from @p fd, the descriptor whose
    /// fstat() gave the entry its size, so the path is never opened twice and
    /// a file replaced meanwhile cannot slip in. A file that grew is cut at the
    /// recorded size; one that shrank fails, since the member would be short.
    ///
    /// @param entry Entry with the member name, metadata, and size.
    /// @param fd Open descriptor of the regular file, or -1 for other entries.
    /// @param source Path of the file on disk, for messages.
    /// @throws std::runtime_error If the header or data cannot be written, the
    ///         file cannot be read, or it shrank while it was archived.
    void write(struct archive_entry *entry, int fd, const std::filesystem::path &source) const
    {
        struct archive_entry *sparse = nullptr;
        struct archive_entry *current = entry;
        archive_entry_linkify(links, &current, &sparse);
        if (current == nullptr)
            return;
        const std::string name = archive_entry_pathname(current);
        if (archive_write_header(writer, current) < ARCHIVE_WARN)
            throw std::runtime_error(archive_error(writer, "Unable to archive " + name));
        if (fd >= 0 && archive_entry_filetype(current) == AE_IFREG &&
            archive_entry_hardlink(current) == nullptr && archive_entry_size(current) > 0)
            write_file_data(fd, source, name, archive_entry_size(current));
        if (archive_write_finish_entry(writer) < ARCHIVE_WARN)
            throw std::runtime_error(archive_error(writer, "Unable to archive " + name));
    }

    /// @brief Copies the first @p size bytes of an open file into the current member.
    ///
    /// @param fd Open descriptor of the file; read from offset 0 with pread().
    /// @param source Path of the file on disk, for messages.
    /// @param name Member name, for messages.
    /// @param size Size recorded in the member header.
    /// @throws std::runtime_error If reading or writing fails, or the file ends early.
    void write_file_data(int fd, const std::filesystem::path &source, const std::string &name,
                         la_int64_t size) const
    {
        std::vector<char> buffer(static_cast<std::size_t>(1) << 16);
        la_int64_t offset = 0;
        while (offset < size)
        {
            const auto wanted = static_cast<std::size_t>(
                std::min<la_int64_t>(size - offset, static_cast<la_int64_t>(buffer.size())));
            const ssize_t count = ::pread(fd, buffer.data(), wanted, static_cast<off_t>(offset));
            if (count < 0 && errno == EINTR)
                continue;
            if (count < 0)
                throw std::runtime_error("Unable to read " + source.string() + ": " +
                                         std::generic_category().message(errno));
            if (count == 0)
                throw std::runtime_error(source.string() + " shrank from " + std::to_string(size) +
                                         " to " + std::to_string(offset) +
                                         " bytes while it was archived as " + name +
                                         "; archive it again once nothing writes to it.");
            if (archive_write_data(writer, buffer.data(), static_cast<std::size_t>(count)) < 0)
                throw std::runtime_error(archive_error(writer, "Unable to archive " + name));
            offset += count;
        }
    }
};

TarWriter::TarWriter(const std::filesystem::path &output, ArchiveCompression compression)
    : impl_(std::make_unique<Impl>())
{
    impl_->output = output;
    impl_->temporary = output.parent_path() / ("." + output.filename().string() + ".partial");
    impl_->writer = archive_write_new();
    impl_->disk = archive_read_disk_new();
    if (impl_->writer == nullptr || impl_->disk == nullptr)
        throw std::runtime_error("Unable to allocate libarchive handles.");
    int filter_status = ARCHIVE_OK;
    switch (compression)
    {
    case ArchiveCompression::None:
        break;
    case ArchiveCompression::Gzip:
        filter_status = archive_write_add_filter_gzip(impl_->writer);
        break;
    case ArchiveCompression::Bzip2:
        filter_status = archive_write_add_filter_bzip2(impl_->writer);
        break;
    case ArchiveCompression::Xz:
        filter_status = archive_write_add_filter_xz(impl_->writer);
        break;
    case ArchiveCompression::Zstd:
        filter_status = archive_write_add_filter_zstd(impl_->writer);
        break;
    }
    if (archive_write_set_format_pax_restricted(impl_->writer) != ARCHIVE_OK ||
        filter_status != ARCHIVE_OK)
        throw std::runtime_error(
            archive_error(impl_->writer, "Unable to configure " + output.string()));
    archive_write_set_bytes_in_last_block(impl_->writer, 1);
    impl_->links = archive_entry_linkresolver_new();
    archive_entry_linkresolver_set_strategy(impl_->links, archive_format(impl_->writer));
    if (archive_write_open_filename(impl_->writer, impl_->temporary.c_str()) != ARCHIVE_OK)
        throw std::runtime_error(
            archive_error(impl_->writer, "Unable to create " + impl_->temporary.string()));
}

TarWriter::~TarWriter() = default;

void TarWriter::add_path(const std::filesystem::path &source, const std::string &name,
                         const ArchiveEntryOwner &owner, std::optional<std::uint32_t> mode)
{
    const std::unique_ptr<struct archive_entry, decltype(&archive_entry_free)> entry(
        archive_entry_new(), archive_entry_free);
    archive_entry_copy_sourcepath(entry.get(), source.c_str());
    // Regular files are opened here so that files without owner-read
    // permission (rootless builds) still have their xattrs read.
    // The size and metadata of a regular file come from fstat() on the descriptor
    // its data is read from, so both describe the same file.
    struct stat info{};
    if (::lstat(source.c_str(), &info) != 0)
        throw std::runtime_error("Unable to inspect " + source.string() + ": " +
                                 core::errno_text(errno));
    FileDescriptor file;
    if (S_ISREG(info.st_mode))
    {
        file.fd = open_owned_file_for_reading(source);
        if (::fstat(file.fd, &info) != 0)
            throw std::runtime_error("Unable to inspect " + source.string() + ": " +
                                     std::generic_category().message(errno));
        if (!S_ISREG(info.st_mode))
            throw std::runtime_error(source.string() + " stopped being a regular file while "
                                                       "it was archived.");
    }
    if (archive_read_disk_entry_from_file(impl_->disk, entry.get(), file.fd, &info) < ARCHIVE_WARN)
        throw std::runtime_error(
            archive_error(impl_->disk, "Unable to inspect " + source.string()));
    archive_entry_copy_pathname(entry.get(), name.c_str());
    Impl::apply_owner(entry.get(), owner);
    if (mode)
        archive_entry_set_perm(entry.get(), static_cast<mode_t>(*mode & 07777));
    impl_->write(entry.get(), file.fd, source);
}

void TarWriter::add_data(const std::string &name, std::string_view data, std::uint32_t mode,
                         const ArchiveEntryOwner &owner)
{
    const std::unique_ptr<struct archive_entry, decltype(&archive_entry_free)> entry(
        archive_entry_new(), archive_entry_free);
    archive_entry_copy_pathname(entry.get(), name.c_str());
    archive_entry_set_filetype(entry.get(), AE_IFREG);
    archive_entry_set_perm(entry.get(), static_cast<mode_t>(mode & 07777));
    archive_entry_set_size(entry.get(), static_cast<la_int64_t>(data.size()));
    archive_entry_set_mtime(entry.get(), std::time(nullptr), 0);
    Impl::apply_owner(entry.get(), owner);
    const std::string &member = name;
    if (archive_write_header(impl_->writer, entry.get()) < ARCHIVE_WARN ||
        (!data.empty() && archive_write_data(impl_->writer, data.data(), data.size()) < 0) ||
        archive_write_finish_entry(impl_->writer) < ARCHIVE_WARN)
        throw std::runtime_error(archive_error(impl_->writer, "Unable to archive " + member));
}

void TarWriter::add_tree(const std::filesystem::path &root, const std::string &prefix,
                         const std::function<bool(const std::string &)> &skip,
                         const std::function<ArchiveEntryOwner(const std::string &)> &owner_of)
{
    add_path(root, prefix, owner_of("/"));
    std::vector<std::pair<std::filesystem::path, std::string>> pending = {{root, "/"}};
    while (!pending.empty())
    {
        const auto [directory, in_root] = pending.back();
        pending.pop_back();
        std::vector<std::string> names;
        std::error_code error;
        for (const auto &child : std::filesystem::directory_iterator(directory, error))
            names.push_back(child.path().filename().string());
        if (error)
            throw std::runtime_error("Unable to read " + directory.string() + ": " +
                                     error.message());
        std::ranges::sort(names);
        std::vector<std::pair<std::filesystem::path, std::string>> subdirectories;
        for (const std::string &child : names)
        {
            const std::string child_in_root =
                std::format("{}/{}", in_root == "/" ? std::string_view{} : in_root, child);
            if (skip && skip(child_in_root))
                continue;
            const std::filesystem::path source = directory / child;
            add_path(source, prefix + child_in_root, owner_of(child_in_root));
            struct stat info{};
            if (::lstat(source.c_str(), &info) == 0 && S_ISDIR(info.st_mode))
                subdirectories.emplace_back(source, child_in_root);
        }
        // Each directory is written before its children, in sorted order.
        for (const auto &subdirectory : std::ranges::reverse_view(subdirectories))
            pending.push_back(subdirectory);
    }
}

void TarWriter::close()
{
    if (impl_->closed)
        return;
    if (archive_write_close(impl_->writer) != ARCHIVE_OK)
        throw std::runtime_error(
            archive_error(impl_->writer, "Unable to finish " + impl_->output.string()));
    std::error_code error;
    std::filesystem::rename(impl_->temporary, impl_->output, error);
    if (error)
        throw std::runtime_error("Unable to move " + impl_->output.string() +
                                 " into place: " + error.message());
    impl_->closed = true;
}

namespace
{
/// @brief Opens an archive for reading with the filters and formats sources use.
/// @param path Archive to open.
/// @param raw Whether to read one compressed file (no archive format).
/// @return Open reader.
/// @throws std::runtime_error If the archive cannot be opened, or is in a
///         compression the linked libarchive lacks built-in support for.
std::unique_ptr<struct archive, decltype(&archive_read_free)>
open_reader(const std::filesystem::path &path, bool raw)
{
    std::unique_ptr<struct archive, decltype(&archive_read_free)> reader(archive_read_new(),
                                                                         archive_read_free);
    if (!reader)
        throw std::runtime_error("Unable to allocate a libarchive reader.");
    enable_source_filters(reader.get(), path);
    if (!raw)
        enable_source_formats(reader.get());
    else if (archive_read_support_format_raw(reader.get()) != ARCHIVE_OK)
        throw std::runtime_error(archive_error(reader.get(), "Unable to enable raw reading"));
    if (archive_read_open_filename(reader.get(), path.c_str(), 1 << 16) != ARCHIVE_OK)
        throw std::runtime_error(archive_error(reader.get(), "Unable to open " + path.string()));
    return reader;
}

/// @brief Reads the remaining data of the current member.
std::string read_member_data(struct archive *reader, const std::string &what)
{
    std::string data;
    std::array<char, 1 << 16> buffer{};
    for (;;)
    {
        const la_ssize_t count = archive_read_data(reader, buffer.data(), buffer.size());
        if (count == 0)
            return data;
        if (count < 0)
            throw std::runtime_error(archive_error(reader, "Unable to read " + what));
        data.append(buffer.data(), static_cast<std::size_t>(count));
    }
}
} // namespace

std::vector<ArchiveMemberInfo> list_archive(const std::filesystem::path &archive)
{
    auto reader = open_reader(archive, false);
    std::vector<ArchiveMemberInfo> members;
    struct archive_entry *entry = nullptr;
    for (int status = 0; (status = archive_read_next_header(reader.get(), &entry)) != ARCHIVE_EOF;)
    {
        if (status < ARCHIVE_WARN)
            throw std::runtime_error(
                archive_error(reader.get(), "Unable to read " + archive.string()));
        ArchiveMemberInfo info;
        info.name = archive_entry_pathname(entry) != nullptr ? archive_entry_pathname(entry) : "";
        const char *hardlink = archive_entry_hardlink(entry);
        const char *symlink = archive_entry_symlink(entry);
        const mode_t type = archive_entry_filetype(entry);
        info.type = hardlink != nullptr ? 'h'
                    : type == AE_IFREG  ? 'f'
                    : type == AE_IFDIR  ? 'd'
                    : type == AE_IFLNK  ? 'l'
                                        : 'o';
        info.link = hardlink != nullptr ? hardlink : (symlink != nullptr ? symlink : "");
        info.mode = static_cast<std::uint32_t>(archive_entry_perm(entry));
        info.uid = static_cast<std::uint64_t>(archive_entry_uid(entry));
        info.gid = static_cast<std::uint64_t>(archive_entry_gid(entry));
        info.uname = archive_entry_uname(entry) != nullptr ? archive_entry_uname(entry) : "";
        info.gname = archive_entry_gname(entry) != nullptr ? archive_entry_gname(entry) : "";
        info.size = static_cast<std::uint64_t>(archive_entry_size(entry));
        members.push_back(std::move(info));
    }
    return members;
}

std::optional<std::string> single_top_directory(const std::vector<ArchiveMemberInfo> &members)
{
    std::optional<std::string> top;
    for (const ArchiveMemberInfo &member : members)
    {
        std::string_view name = member.name;
        while (name.starts_with("./"))
            name.remove_prefix(2);
        if (name.empty() || name == ".")
            continue;
        const std::size_t slash = name.find('/');
        // A member at the top level that is not a directory leaves no single top.
        const bool nested = slash != std::string_view::npos && slash + 1 < name.size();
        if (!nested && member.type != 'd')
            return std::nullopt;
        const std::string first(name.substr(0, slash));
        if (top && *top != first)
            return std::nullopt;
        top = first;
    }
    return top;
}

std::optional<std::string> read_archive_member(const std::filesystem::path &archive,
                                               std::string_view name)
{
    auto reader = open_reader(archive, false);
    struct archive_entry *entry = nullptr;
    for (int status = 0; (status = archive_read_next_header(reader.get(), &entry)) != ARCHIVE_EOF;)
    {
        if (status < ARCHIVE_WARN)
            throw std::runtime_error(
                archive_error(reader.get(), "Unable to read " + archive.string()));
        const char *member = archive_entry_pathname(entry);
        if (member != nullptr && name == member)
            return read_member_data(reader.get(), std::string(name));
    }
    return std::nullopt;
}

std::map<std::string, std::string> read_archive_members(const std::filesystem::path &archive,
                                                        const std::set<std::string> &names)
{
    std::map<std::string, std::string> contents;
    if (names.empty())
        return contents;
    auto reader = open_reader(archive, false);
    struct archive_entry *entry = nullptr;
    for (int status = 0; (status = archive_read_next_header(reader.get(), &entry)) != ARCHIVE_EOF;)
    {
        if (status < ARCHIVE_WARN)
            throw std::runtime_error(
                archive_error(reader.get(), "Unable to read " + archive.string()));
        const char *member = archive_entry_pathname(entry);
        if (member == nullptr || archive_entry_filetype(entry) != AE_IFREG)
            continue;
        const std::string name(member);
        if (names.contains(name) && !contents.contains(name))
        {
            contents.emplace(name, read_member_data(reader.get(), name));
            if (contents.size() == names.size())
                break;
        }
    }
    return contents;
}

std::string decompress_file(const std::filesystem::path &input)
{
    auto reader = open_reader(input, true);
    struct archive_entry *entry = nullptr;
    if (archive_read_next_header(reader.get(), &entry) != ARCHIVE_OK)
        throw std::runtime_error(archive_error(reader.get(), "Unable to read " + input.string()));
    return read_member_data(reader.get(), input.string());
}

std::string archive_library_version()
{
    return archive_version_details();
}

std::vector<std::string> missing_archive_filters()
{
    std::vector<std::string> missing;
    const std::array<std::pair<const char *, int (*)(struct archive *)>, 4> filters = {
        {{"gzip", archive_write_add_filter_gzip},
         {"bzip2", archive_write_add_filter_bzip2},
         {"xz", archive_write_add_filter_xz},
         {"zstd", archive_write_add_filter_zstd}}};
    for (const auto &[name, add_filter] : filters)
    {
        const std::unique_ptr<struct archive, decltype(&archive_write_free)> writer(
            archive_write_new(), archive_write_free);
        // Without the library, libarchive falls back to an external
        // program (ARCHIVE_WARN); alfs-next wants it built in.
        if (!writer || add_filter(writer.get()) != ARCHIVE_OK)
            missing.emplace_back(name);
    }
    return missing;
}

void compress_file_zstd(const std::filesystem::path &input, const std::filesystem::path &output)
{
    std::unique_ptr<struct archive, decltype(&archive_write_free)> writer(archive_write_new(),
                                                                          archive_write_free);
    if (!writer || archive_write_add_filter_zstd(writer.get()) != ARCHIVE_OK ||
        archive_write_set_format_raw(writer.get()) != ARCHIVE_OK)
        throw std::runtime_error(archive_error(writer.get(), "Unable to configure zstd"));
    archive_write_set_bytes_in_last_block(writer.get(), 1);
    const std::filesystem::path temporary =
        output.parent_path() / ("." + output.filename().string() + ".partial");
    // Removes the partial file on every failure, a read error or a failed rename too.
    struct PartialFile
    {
        const std::filesystem::path &path;
        bool keep = false;
        explicit PartialFile(const std::filesystem::path &partial_path)
            : path(partial_path)
        {
        }
        PartialFile(const PartialFile &) = delete;
        PartialFile &operator=(const PartialFile &) = delete;
        PartialFile(PartialFile &&) = delete;
        PartialFile &operator=(PartialFile &&) = delete;
        ~PartialFile()
        {
            std::error_code ignored;
            if (!keep)
                std::filesystem::remove(path, ignored);
        }
    } partial(temporary);
    if (archive_write_open_filename(writer.get(), temporary.c_str()) != ARCHIVE_OK)
        throw std::runtime_error(
            archive_error(writer.get(), "Unable to create " + temporary.string()));
    const std::unique_ptr<struct archive_entry, decltype(&archive_entry_free)> entry(
        archive_entry_new(), archive_entry_free);
    archive_entry_set_pathname(entry.get(), "data");
    archive_entry_set_filetype(entry.get(), AE_IFREG);
    archive_entry_set_perm(entry.get(), 0644);
    archive_entry_set_size(entry.get(), static_cast<la_int64_t>(std::filesystem::file_size(input)));
    bool ok = archive_write_header(writer.get(), entry.get()) >= ARCHIVE_WARN;
    if (ok)
        read_file_chunks(input,
                         [&](const char *data, std::size_t size)
                         {
                             if (archive_write_data(writer.get(), data, size) < 0)
                                 ok = false;
                         });
    ok = ok && archive_write_close(writer.get()) == ARCHIVE_OK;
    if (!ok)
        throw std::runtime_error(
            archive_error(writer.get(), "Unable to compress " + input.string()));
    std::error_code error;
    std::filesystem::rename(temporary, output, error);
    if (error)
        throw std::runtime_error("Unable to move " + output.string() +
                                 " into place: " + error.message());
    partial.keep = true;
}
} // namespace alfs::runner
