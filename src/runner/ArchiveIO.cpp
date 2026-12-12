#include "alfs/runner/ArchiveIO.hpp"
#include <archive.h>
#include <archive_entry.h>
#include <algorithm>
#include <array>
#include <cerrno>
#include <cstring>
#include <ctime>
#include <fcntl.h>
#include <stdexcept>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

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
            ~FileDescriptor()
            {
                if (fd >= 0)
                    ::close(fd);
            }
        };

        /// @brief Opens a file for reading, granting owner-read temporarily when needed.
        int open_readable(const std::filesystem::path &path)
        {
            int fd = ::open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
            if (fd >= 0)
                return fd;
            const int open_error = errno;
            struct stat info
            {
            };
            if ((open_error != EACCES && open_error != EPERM) ||
                ::lstat(path.c_str(), &info) != 0 || !S_ISREG(info.st_mode) ||
                info.st_uid != ::geteuid())
                throw std::runtime_error("Unable to read " + path.string() + ": " +
                                         std::strerror(open_error));
            const mode_t original = info.st_mode & 07777;
            if (::chmod(path.c_str(), original | S_IRUSR) != 0)
                throw std::runtime_error("Unable to read " + path.string() + ": " +
                                         std::strerror(errno));
            fd = ::open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
            const int retry_error = errno;
            // Restore the exact mode, set-user-ID and set-group-ID bits included.
            const int restore = ::chmod(path.c_str(), original);
            if (fd < 0)
                throw std::runtime_error("Unable to read " + path.string() + ": " +
                                         std::strerror(retry_error));
            if (restore != 0)
            {
                ::close(fd);
                throw std::runtime_error("Unable to restore the mode of " + path.string());
            }
            return fd;
        }

        /// @brief Copies extracted member data from the reader to the disk writer.
        void copy_member_data(struct archive *reader, struct archive *writer,
                              const std::string &name)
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
    } // namespace

    void extract_archive(const std::filesystem::path &archive,
                         const std::filesystem::path &destination)
    {
        std::unique_ptr<struct archive, decltype(&archive_read_free)> reader(archive_read_new(),
                                                                             archive_read_free);
        std::unique_ptr<struct archive, decltype(&archive_write_free)> writer(
            archive_write_disk_new(), archive_write_free);
        if (!reader || !writer)
            throw std::runtime_error("Unable to allocate libarchive handles.");
        archive_read_support_filter_all(reader.get());
        archive_read_support_format_all(reader.get());
        archive_write_disk_set_options(writer.get(), ARCHIVE_EXTRACT_TIME |
                                                         ARCHIVE_EXTRACT_SECURE_SYMLINKS |
                                                         ARCHIVE_EXTRACT_SECURE_NODOTDOT);
        if (archive_read_open_filename(reader.get(), archive.c_str(), 1 << 16) != ARCHIVE_OK)
            throw std::runtime_error(
                archive_error(reader.get(), "Unable to open " + archive.string()));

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
                throw std::runtime_error(
                    archive_error(writer.get(), "Unable to extract " + name));
            if (archive_entry_size(entry) > 0)
                copy_member_data(reader.get(), writer.get(), name);
            if (archive_write_finish_entry(writer.get()) < ARCHIVE_WARN)
                throw std::runtime_error(
                    archive_error(writer.get(), "Unable to finish " + name));
        }
        if (archive_write_close(writer.get()) < ARCHIVE_WARN)
            throw std::runtime_error(
                archive_error(writer.get(), "Unable to finish extracting " + archive.string()));
    }

    void read_file_chunks(const std::filesystem::path &path,
                          const std::function<void(const char *, std::size_t)> &consume)
    {
        FileDescriptor file{open_readable(path)};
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
                                         std::strerror(errno));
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

        /// @brief Writes a header (resolving hard links) and the file data.
        void write(struct archive_entry *entry, const std::filesystem::path *source)
        {
            struct archive_entry *sparse = nullptr;
            struct archive_entry *current = entry;
            archive_entry_linkify(links, &current, &sparse);
            if (current == nullptr)
                return;
            const std::string name = archive_entry_pathname(current);
            if (archive_write_header(writer, current) < ARCHIVE_WARN)
                throw std::runtime_error(archive_error(writer, "Unable to archive " + name));
            if (source != nullptr && archive_entry_filetype(current) == AE_IFREG &&
                archive_entry_hardlink(current) == nullptr && archive_entry_size(current) > 0)
            {
                la_int64_t remaining = archive_entry_size(current);
                read_file_chunks(*source, [&](const char *data, std::size_t size)
                {
                    // A file that grew meanwhile is cut at its recorded size.
                    const auto usable = static_cast<std::size_t>(
                        std::min<la_int64_t>(remaining, static_cast<la_int64_t>(size)));
                    if (usable > 0 && archive_write_data(writer, data, usable) < 0)
                        throw std::runtime_error(archive_error(writer, "Unable to archive " + name));
                    remaining -= static_cast<la_int64_t>(usable);
                });
                if (remaining > 0)
                    throw std::runtime_error(name + " shrank while it was archived.");
            }
            if (archive_write_finish_entry(writer) < ARCHIVE_WARN)
                throw std::runtime_error(archive_error(writer, "Unable to archive " + name));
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
            throw std::runtime_error(archive_error(impl_->writer, "Unable to configure " +
                                                                      output.string()));
        archive_write_set_bytes_in_last_block(impl_->writer, 1);
        impl_->links = archive_entry_linkresolver_new();
        archive_entry_linkresolver_set_strategy(impl_->links, archive_format(impl_->writer));
        if (archive_write_open_filename(impl_->writer, impl_->temporary.c_str()) != ARCHIVE_OK)
            throw std::runtime_error(archive_error(impl_->writer, "Unable to create " +
                                                                      impl_->temporary.string()));
    }

    TarWriter::~TarWriter() = default;

    void TarWriter::add_path(const std::filesystem::path &source, const std::string &name,
                             const ArchiveEntryOwner &owner, std::optional<std::uint32_t> mode)
    {
        std::unique_ptr<struct archive_entry, decltype(&archive_entry_free)> entry(
            archive_entry_new(), archive_entry_free);
        archive_entry_copy_sourcepath(entry.get(), source.c_str());
        // Regular files are opened here so that files without owner-read
        // permission (rootless builds) still have their xattrs read.
        struct stat info
        {
        };
        if (::lstat(source.c_str(), &info) != 0)
            throw std::runtime_error("Unable to inspect " + source.string() + ": " +
                                     std::strerror(errno));
        FileDescriptor file;
        if (S_ISREG(info.st_mode))
            file.fd = open_readable(source);
        if (archive_read_disk_entry_from_file(impl_->disk, entry.get(), file.fd, &info) <
            ARCHIVE_WARN)
            throw std::runtime_error(archive_error(impl_->disk, "Unable to inspect " +
                                                                    source.string()));
        archive_entry_copy_pathname(entry.get(), name.c_str());
        Impl::apply_owner(entry.get(), owner);
        if (mode)
            archive_entry_set_perm(entry.get(), static_cast<mode_t>(*mode & 07777));
        impl_->write(entry.get(), &source);
    }

    void TarWriter::add_data(const std::string &name, std::string_view data, std::uint32_t mode,
                             const ArchiveEntryOwner &owner)
    {
        std::unique_ptr<struct archive_entry, decltype(&archive_entry_free)> entry(
            archive_entry_new(), archive_entry_free);
        archive_entry_copy_pathname(entry.get(), name.c_str());
        archive_entry_set_filetype(entry.get(), AE_IFREG);
        archive_entry_set_perm(entry.get(), static_cast<mode_t>(mode & 07777));
        archive_entry_set_size(entry.get(), static_cast<la_int64_t>(data.size()));
        archive_entry_set_mtime(entry.get(), std::time(nullptr), 0);
        Impl::apply_owner(entry.get(), owner);
        const std::string member = name;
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
            std::sort(names.begin(), names.end());
            std::vector<std::pair<std::filesystem::path, std::string>> subdirectories;
            for (const std::string &child : names)
            {
                const std::string child_in_root = in_root == "/" ? "/" + child : in_root + "/" + child;
                if (skip && skip(child_in_root))
                    continue;
                const std::filesystem::path source = directory / child;
                add_path(source, prefix + child_in_root, owner_of(child_in_root));
                struct stat info
                {
                };
                if (::lstat(source.c_str(), &info) == 0 && S_ISDIR(info.st_mode))
                    subdirectories.emplace_back(source, child_in_root);
            }
            // Each directory is written before its children, in sorted order.
            for (auto it = subdirectories.rbegin(); it != subdirectories.rend(); ++it)
                pending.push_back(*it);
        }
    }

    void TarWriter::close()
    {
        if (impl_->closed)
            return;
        if (archive_write_close(impl_->writer) != ARCHIVE_OK)
            throw std::runtime_error(archive_error(impl_->writer, "Unable to finish " +
                                                                      impl_->output.string()));
        std::error_code error;
        std::filesystem::rename(impl_->temporary, impl_->output, error);
        if (error)
            throw std::runtime_error("Unable to move " + impl_->output.string() +
                                     " into place: " + error.message());
        impl_->closed = true;
    }

    namespace
    {
        /// @brief Opens an archive for reading with every filter and format.
        std::unique_ptr<struct archive, decltype(&archive_read_free)> open_reader(
            const std::filesystem::path &path, bool raw)
        {
            std::unique_ptr<struct archive, decltype(&archive_read_free)> reader(
                archive_read_new(), archive_read_free);
            if (!reader)
                throw std::runtime_error("Unable to allocate a libarchive reader.");
            archive_read_support_filter_all(reader.get());
            if (raw)
                archive_read_support_format_raw(reader.get());
            else
                archive_read_support_format_all(reader.get());
            if (archive_read_open_filename(reader.get(), path.c_str(), 1 << 16) != ARCHIVE_OK)
                throw std::runtime_error(archive_error(reader.get(), "Unable to open " +
                                                                         path.string()));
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
        for (int status; (status = archive_read_next_header(reader.get(), &entry)) != ARCHIVE_EOF;)
        {
            if (status < ARCHIVE_WARN)
                throw std::runtime_error(archive_error(reader.get(), "Unable to read " +
                                                                         archive.string()));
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

    std::optional<std::string> read_archive_member(const std::filesystem::path &archive,
                                                   std::string_view name)
    {
        auto reader = open_reader(archive, false);
        struct archive_entry *entry = nullptr;
        for (int status; (status = archive_read_next_header(reader.get(), &entry)) != ARCHIVE_EOF;)
        {
            if (status < ARCHIVE_WARN)
                throw std::runtime_error(archive_error(reader.get(), "Unable to read " +
                                                                         archive.string()));
            const char *member = archive_entry_pathname(entry);
            if (member != nullptr && name == member)
                return read_member_data(reader.get(), std::string(name));
        }
        return std::nullopt;
    }

    std::string decompress_file(const std::filesystem::path &input)
    {
        auto reader = open_reader(input, true);
        struct archive_entry *entry = nullptr;
        if (archive_read_next_header(reader.get(), &entry) != ARCHIVE_OK)
            throw std::runtime_error(archive_error(reader.get(), "Unable to read " +
                                                                     input.string()));
        return read_member_data(reader.get(), input.string());
    }

    std::string archive_library_version()
    {
        return archive_version_details();
    }

    std::vector<std::string> missing_archive_filters()
    {
        std::vector<std::string> missing;
        const std::array<std::pair<const char *, int (*)(struct archive *)>, 4> filters = {{
            {"gzip", archive_write_add_filter_gzip},
            {"bzip2", archive_write_add_filter_bzip2},
            {"xz", archive_write_add_filter_xz},
            {"zstd", archive_write_add_filter_zstd}}};
        for (const auto &[name, add_filter] : filters)
        {
            std::unique_ptr<struct archive, decltype(&archive_write_free)> writer(
                archive_write_new(), archive_write_free);
            // Without the library, libarchive falls back to an external
            // program (ARCHIVE_WARN); alfs-next wants it built in.
            if (!writer || add_filter(writer.get()) != ARCHIVE_OK)
                missing.emplace_back(name);
        }
        return missing;
    }

    void compress_file_zstd(const std::filesystem::path &input,
                            const std::filesystem::path &output)
    {
        std::unique_ptr<struct archive, decltype(&archive_write_free)> writer(archive_write_new(),
                                                                              archive_write_free);
        if (!writer || archive_write_add_filter_zstd(writer.get()) != ARCHIVE_OK ||
            archive_write_set_format_raw(writer.get()) != ARCHIVE_OK)
            throw std::runtime_error(archive_error(writer.get(), "Unable to configure zstd"));
        archive_write_set_bytes_in_last_block(writer.get(), 1);
        const std::filesystem::path temporary =
            output.parent_path() / ("." + output.filename().string() + ".partial");
        if (archive_write_open_filename(writer.get(), temporary.c_str()) != ARCHIVE_OK)
            throw std::runtime_error(archive_error(writer.get(), "Unable to create " +
                                                                     temporary.string()));
        std::unique_ptr<struct archive_entry, decltype(&archive_entry_free)> entry(
            archive_entry_new(), archive_entry_free);
        archive_entry_set_pathname(entry.get(), "data");
        archive_entry_set_filetype(entry.get(), AE_IFREG);
        archive_entry_set_perm(entry.get(), 0644);
        archive_entry_set_size(entry.get(),
                               static_cast<la_int64_t>(std::filesystem::file_size(input)));
        bool ok = archive_write_header(writer.get(), entry.get()) >= ARCHIVE_WARN;
        if (ok)
            read_file_chunks(input, [&](const char *data, std::size_t size)
            {
                if (archive_write_data(writer.get(), data, size) < 0)
                    ok = false;
            });
        ok = ok && archive_write_close(writer.get()) == ARCHIVE_OK;
        std::error_code error;
        if (!ok)
        {
            const std::string message = archive_error(writer.get(), "Unable to compress " +
                                                                        input.string());
            std::filesystem::remove(temporary, error);
            throw std::runtime_error(message);
        }
        std::filesystem::rename(temporary, output, error);
        if (error)
            throw std::runtime_error("Unable to move " + output.string() + " into place: " +
                                     error.message());
    }
} // namespace alfs::runner
