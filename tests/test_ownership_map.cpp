#include "alfs/runner/OwnershipMap.hpp"

#include <filesystem>
#include <fstream>
#include <iterator>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>

#include <sys/stat.h>

#include "TestSupport.hpp"
#include "TestTempDir.hpp"

namespace
{
using alfs::runner::ensure_ownership_map;
using alfs::runner::has_ownership_map;
using alfs::runner::kOwnershipMapPath;
using alfs::runner::OwnershipMapAdoption;
using alfs::runner::prepare_ownership_map;
using alfs::runner::read_ownership_map;
using alfs::test::require;

/// @brief Writes a file, creating its parent directories.
/// @param path File to write.
/// @param text Contents.
/// @throws std::runtime_error If the file cannot be written.
void write_text(const std::filesystem::path &path, std::string_view text)
{
    std::filesystem::create_directories(path.parent_path());
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    output << text;
    output.close();
    require(static_cast<bool>(output), "cannot write " + path.string());
}

/// @brief Reads a whole file.
/// @param path File to read.
/// @return The contents.
/// @throws std::runtime_error If the file cannot be opened.
std::string read_text(const std::filesystem::path &path)
{
    std::ifstream input(path, std::ios::binary);
    require(static_cast<bool>(input), "cannot read " + path.string());
    return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
}

/// @brief Tells whether a call throws a runtime error whose message contains a text.
/// @param call Callable to run.
/// @param text Expected part of the message.
/// @return True when it threw such an error.
/// @throws None beyond what @p call throws other than std::runtime_error.
template <typename Call>
bool throws_with(const Call &call, std::string_view text)
{
    try
    {
        call();
    }
    catch (const std::runtime_error &error)
    {
        return std::string_view(error.what()).find(text) != std::string_view::npos;
    }
    return false;
}

/// @brief Tells whether a directory holds no entries.
/// @param path Directory to inspect.
/// @return True when it is empty.
/// @throws std::filesystem::filesystem_error If it cannot be read.
bool is_empty_directory(const std::filesystem::path &path)
{
    return std::filesystem::directory_iterator(path) == std::filesystem::directory_iterator();
}

/// @brief Gives a rootfs the installed-package database of an existing build.
/// @param rootfs Target rootfs.
/// @throws std::runtime_error If the file cannot be written.
void make_existing_build(const std::filesystem::path &rootfs)
{
    write_text(rootfs / "var/lib/alfs/installed.json", "{\"packages\": {}}\n");
}

/// @brief Writes a checkpoint that names a rootfs.
/// @param log_dir Logs directory.
/// @param rootfs Path the checkpoint records.
/// @throws std::runtime_error If the file cannot be written.
void write_checkpoint(const std::filesystem::path &log_dir, const std::filesystem::path &rootfs)
{
    write_text(log_dir / "build-state.json",
               R"({"version": 8, "rootfs": ")" + rootfs.string() + "\"}\n");
}

/// @brief A new rootfs gets `var/lib/alfs` and an empty map only its owner can read.
void test_prepare_creates_private_map()
{
    const alfs::test::TempDir root("alfs-ownership-map");
    const std::filesystem::path rootfs = root.path() / "rootfs";
    std::filesystem::create_directories(rootfs);

    const std::filesystem::path map = prepare_ownership_map(rootfs);
    require(map == rootfs / kOwnershipMapPath, "the map is var/lib/alfs/ownership-map.tsv");
    require(std::filesystem::is_regular_file(std::filesystem::symlink_status(map)),
            "the map is a regular file");
    require(std::filesystem::status(map).permissions() ==
                (std::filesystem::perms::owner_read | std::filesystem::perms::owner_write),
            "the map has mode 0600");
    require(read_text(map).empty(), "a new map is empty");

    write_text(map, "/etc/shadow\t0\t42\n");
    (void)prepare_ownership_map(rootfs);
    require(read_text(map) == "/etc/shadow\t0\t42\n", "preparing again keeps the rows");
}

/// @brief A link in place of a directory on the way, or of the map, is refused before
/// anything is written through it.
void test_prepare_refuses_planted_links()
{
    for (const std::string_view link : {"var", "var/lib", "var/lib/alfs"})
    {
        const alfs::test::TempDir root("alfs-ownership-map");
        const std::filesystem::path rootfs = root.path() / "rootfs";
        const std::filesystem::path outside = root.path() / "outside";
        std::filesystem::create_directories(outside);
        std::filesystem::create_directories((rootfs / link).parent_path());
        std::filesystem::create_directory_symlink(outside, rootfs / link);

        require(throws_with([&] { (void)prepare_ownership_map(rootfs); }, "symbolic link"),
                "a link at " + std::string(link) + " is refused");
        require(is_empty_directory(outside), "nothing is created through " + std::string(link));
    }

    const alfs::test::TempDir root("alfs-ownership-map");
    const std::filesystem::path rootfs = root.path() / "rootfs";
    const std::filesystem::path host_file = root.path() / "host-file";
    write_text(host_file, "host\n");
    std::filesystem::create_directories(rootfs / "var/lib/alfs");
    std::filesystem::create_symlink(host_file, rootfs / kOwnershipMapPath);
    std::filesystem::permissions(host_file, std::filesystem::perms::owner_all);
    require(throws_with([&] { (void)prepare_ownership_map(rootfs); }, "symbolic link"),
            "a link at the map is refused");
    require(read_text(host_file) == "host\n", "the link's target keeps its contents");
    require(std::filesystem::status(host_file).permissions() == std::filesystem::perms::owner_all,
            "the link's target keeps its mode");
}

/// @brief A file in place of a directory, and a directory or FIFO in place of the map, are
/// refused (the FIFO without blocking).
void test_prepare_refuses_wrong_types()
{
    {
        const alfs::test::TempDir root("alfs-ownership-map");
        const std::filesystem::path rootfs = root.path() / "rootfs";
        write_text(rootfs / "var/lib", "not a directory\n");
        require(throws_with([&] { (void)prepare_ownership_map(rootfs); }, "is not a directory"),
                "a file at var/lib is refused");
    }
    {
        const alfs::test::TempDir root("alfs-ownership-map");
        const std::filesystem::path rootfs = root.path() / "rootfs";
        std::filesystem::create_directories(rootfs / kOwnershipMapPath);
        require(throws_with([&] { (void)prepare_ownership_map(rootfs); }, "is not a regular file"),
                "a directory at the map is refused");
    }
    {
        const alfs::test::TempDir root("alfs-ownership-map");
        const std::filesystem::path rootfs = root.path() / "rootfs";
        std::filesystem::create_directories(rootfs / "var/lib/alfs");
        require(::mkfifo((rootfs / kOwnershipMapPath).c_str(), S_IRUSR | S_IWUSR) == 0,
                "the FIFO is created");
        require(throws_with([&] { (void)prepare_ownership_map(rootfs); }, "is not a regular file"),
                "a FIFO at the map is refused");
        require(throws_with([&] { (void)read_ownership_map(rootfs); }, "is not a regular file"),
                "reading a FIFO at the map is refused");
    }
}

/// @brief Reading gives no value without a map and the rows with one.
void test_read_missing_and_present()
{
    const alfs::test::TempDir root("alfs-ownership-map");
    const std::filesystem::path rootfs = root.path() / "rootfs";
    std::filesystem::create_directories(rootfs);
    require(!read_ownership_map(rootfs).has_value(), "a rootfs without var/lib/alfs has no map");
    std::filesystem::create_directories(rootfs / "var/lib/alfs");
    require(!read_ownership_map(rootfs).has_value(), "a rootfs without the file has no map");
    write_text(rootfs / kOwnershipMapPath, "/home/user\t1000\t1000\n");
    const std::optional<std::string> text = read_ownership_map(rootfs);
    require(text.has_value() && *text == "/home/user\t1000\t1000\n", "the rows are read");
}

/// @brief has_ownership_map() sees an entry of any type at the map's path, inside the rootfs.
void test_has_map_counts_any_entry()
{
    const alfs::test::TempDir root("alfs-ownership-map");
    const std::filesystem::path rootfs = root.path() / "rootfs";
    std::filesystem::create_directories(rootfs);
    require(!has_ownership_map(rootfs), "a rootfs without var/lib/alfs has no map");
    std::filesystem::create_directories(rootfs / "var/lib/alfs");
    require(!has_ownership_map(rootfs), "a rootfs without the file has no map");
    write_text(rootfs / kOwnershipMapPath, "");
    require(has_ownership_map(rootfs), "an empty map is a map");
    std::filesystem::remove(rootfs / kOwnershipMapPath);
    std::filesystem::create_symlink("/etc/passwd", rootfs / kOwnershipMapPath);
    require(has_ownership_map(rootfs), "a link at the map's path counts, so its reader refuses it");

    const std::filesystem::path outside = root.path() / "outside";
    write_text(outside / "ownership-map.tsv", "/etc/shadow\t0\t0\n");
    std::filesystem::remove_all(rootfs / "var/lib/alfs");
    std::filesystem::create_directory_symlink(outside, rootfs / "var/lib/alfs");
    bool seen = false;
    try
    {
        seen = has_ownership_map(rootfs);
    }
    catch (const std::runtime_error &)
    {
        // Ignored: without openat2 no link is followed at all, which is as safe.
    }
    require(!seen, "a host map behind a link at var/lib/alfs is not seen");
}

/// @brief Reading never follows a planted link onto a host file.
void test_read_stays_inside_root()
{
    const alfs::test::TempDir root("alfs-ownership-map");
    const std::filesystem::path rootfs = root.path() / "rootfs";
    const std::filesystem::path outside = root.path() / "outside";
    write_text(outside / "ownership-map.tsv", "/etc/shadow\t0\t0\n");
    std::filesystem::create_directories(rootfs / "var/lib");
    // An absolute link resolves inside the rootfs, where nothing is at that path.
    std::filesystem::create_directory_symlink(outside, rootfs / "var/lib/alfs");
    std::optional<std::string> text;
    try
    {
        text = read_ownership_map(rootfs);
    }
    catch (const std::runtime_error &)
    {
        // Ignored: without openat2 no link is followed at all, which is as safe.
    }
    require(!text.has_value(), "the host file behind the link is not read");

    std::filesystem::remove(rootfs / "var/lib/alfs");
    std::filesystem::create_directories(rootfs / "var/lib/alfs");
    std::filesystem::create_symlink(outside / "ownership-map.tsv", rootfs / kOwnershipMapPath);
    require(throws_with([&] { (void)read_ownership_map(rootfs); }, "symbolic link"),
            "a link at the map is refused");
}

/// @brief The map of an earlier build of this rootfs moves into it, also when the checkpoint
/// names the rootfs through a link.
void test_ensure_moves_legacy_map()
{
    for (const bool through_link : {false, true})
    {
        const alfs::test::TempDir root("alfs-ownership-map");
        const std::filesystem::path rootfs = root.path() / "rootfs";
        const std::filesystem::path logs = root.path() / "logs";
        make_existing_build(rootfs);
        const std::filesystem::path named = through_link ? root.path() / "lfs" : rootfs;
        if (through_link)
            std::filesystem::create_directory_symlink(rootfs, named);
        write_checkpoint(logs, named);
        write_text(logs / "ownership-map.tsv", "/etc/shadow\t0\t42\n/home/user\t1000\t1000\n");

        require(ensure_ownership_map(rootfs, logs) == OwnershipMapAdoption::Moved,
                "the map of this rootfs's build is moved");
        require(read_text(rootfs / kOwnershipMapPath) ==
                    "/etc/shadow\t0\t42\n/home/user\t1000\t1000\n",
                "the rows move with it");
        require(std::filesystem::status(rootfs / kOwnershipMapPath).permissions() ==
                    (std::filesystem::perms::owner_read | std::filesystem::perms::owner_write),
                "the moved map has mode 0600");
        require(!std::filesystem::exists(logs / "ownership-map.tsv"),
                "the logs directory no longer holds a copy");
        require(ensure_ownership_map(rootfs, logs) == OwnershipMapAdoption::Present,
                "a second run finds the map in place");
    }
}

/// @brief A map that may belong to another build stays in the logs directory, and the rootfs
/// gets an empty map of its own.
void test_ensure_keeps_other_maps()
{
    enum class Case
    {
        OtherRootfs,
        NewRootfs,
        NoCheckpoint,
        BrokenCheckpoint,
    };
    for (const Case which :
         {Case::OtherRootfs, Case::NewRootfs, Case::NoCheckpoint, Case::BrokenCheckpoint})
    {
        const alfs::test::TempDir root("alfs-ownership-map");
        const std::filesystem::path rootfs = root.path() / "rootfs";
        const std::filesystem::path logs = root.path() / "logs";
        std::filesystem::create_directories(rootfs);
        if (which != Case::NewRootfs)
            make_existing_build(rootfs);
        if (which == Case::OtherRootfs)
        {
            std::filesystem::create_directories(root.path() / "other");
            write_checkpoint(logs, root.path() / "other");
        }
        else if (which == Case::NewRootfs)
            write_checkpoint(logs, rootfs);
        else if (which == Case::BrokenCheckpoint)
            write_text(logs / "build-state.json", "{\"rootfs\": ");
        write_text(logs / "ownership-map.tsv", "/home/user\t1000\t1000\n");

        require(ensure_ownership_map(rootfs, logs) == OwnershipMapAdoption::CreatedBesideLegacy,
                "a map that may be another build's is not moved");
        require(read_text(rootfs / kOwnershipMapPath).empty(), "the rootfs gets an empty map");
        require(read_text(logs / "ownership-map.tsv") == "/home/user\t1000\t1000\n",
                "the other map stays as it was");
    }
}

/// @brief A rootfs with its own map keeps it and ignores the logs directory; one without any
/// map gets an empty one.
void test_ensure_present_and_created()
{
    const alfs::test::TempDir root("alfs-ownership-map");
    const std::filesystem::path rootfs = root.path() / "rootfs";
    const std::filesystem::path logs = root.path() / "logs";
    make_existing_build(rootfs);
    write_checkpoint(logs, rootfs);
    write_text(rootfs / kOwnershipMapPath, "/etc/shadow\t0\t42\n");
    write_text(logs / "ownership-map.tsv", "/etc/shadow\t0\t0\n");
    require(ensure_ownership_map(rootfs, logs) == OwnershipMapAdoption::Present,
            "a rootfs with a map keeps it");
    require(read_text(rootfs / kOwnershipMapPath) == "/etc/shadow\t0\t42\n",
            "the rootfs's rows are kept");
    require(read_text(logs / "ownership-map.tsv") == "/etc/shadow\t0\t0\n",
            "the logs directory's map is left alone");

    const std::filesystem::path fresh = root.path() / "fresh";
    std::filesystem::create_directories(fresh);
    require(ensure_ownership_map(fresh, root.path() / "empty-logs") ==
                OwnershipMapAdoption::Created,
            "a rootfs without any map gets one");
    require(read_text(fresh / kOwnershipMapPath).empty(), "the new map is empty");
    const std::filesystem::path no_logs = root.path() / "no-logs";
    std::filesystem::create_directories(no_logs);
    require(ensure_ownership_map(no_logs, {}) == OwnershipMapAdoption::Created,
            "no logs directory means a new map");
}

/// @brief A planted link stops the adoption before anything moves.
void test_ensure_refuses_planted_link()
{
    const alfs::test::TempDir root("alfs-ownership-map");
    const std::filesystem::path rootfs = root.path() / "rootfs";
    const std::filesystem::path logs = root.path() / "logs";
    const std::filesystem::path outside = root.path() / "outside";
    std::filesystem::create_directories(outside);
    std::filesystem::create_directories(rootfs / "var/lib");
    std::filesystem::create_directory_symlink(outside, rootfs / "var/lib/alfs");
    write_checkpoint(logs, rootfs);
    write_text(logs / "ownership-map.tsv", "/etc/shadow\t0\t42\n");

    require(throws_with([&] { (void)ensure_ownership_map(rootfs, logs); }, "symbolic link"),
            "a link at var/lib/alfs is refused");
    require(is_empty_directory(outside), "nothing is written through the link");
    require(read_text(logs / "ownership-map.tsv") == "/etc/shadow\t0\t42\n",
            "the map stays in the logs directory");
}
} // namespace

int main(int argc, char **argv)
{
    alfs::test::CaseRunner cases(argc, argv);
    cases.run("prepare_creates_private_map", test_prepare_creates_private_map);
    cases.run("prepare_refuses_planted_links", test_prepare_refuses_planted_links);
    cases.run("prepare_refuses_wrong_types", test_prepare_refuses_wrong_types);
    cases.run("read_missing_and_present", test_read_missing_and_present);
    cases.run("has_map_counts_any_entry", test_has_map_counts_any_entry);
    cases.run("read_stays_inside_root", test_read_stays_inside_root);
    cases.run("ensure_moves_legacy_map", test_ensure_moves_legacy_map);
    cases.run("ensure_keeps_other_maps", test_ensure_keeps_other_maps);
    cases.run("ensure_present_and_created", test_ensure_present_and_created);
    cases.run("ensure_refuses_planted_link", test_ensure_refuses_planted_link);
    return cases.finish();
}
