#include "alfs/core/Config.hpp"
#include "alfs/core/CpuPreset.hpp"
#include "alfs/core/PlanInputs.hpp"
#include "alfs/core/Subprocess.hpp"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <sys/utsname.h>

#include "TestSupport.hpp"
#include "TestTempDir.hpp"

namespace
{
namespace core = alfs::core;
using alfs::test::require;

/// @brief A complete preset entry with every key.
constexpr std::string_view kNorthwood = R"toml([[cpu]]
id = "test-northwood"
name = "Pentium 4 (Northwood)"
vendor = "Intel"
family = "NetBurst"
year = 2002
archs = ["i686"]
isa = ["fpu", "tsc", "cx8", "cmov", "mmx", "sse", "sse2"]
march = "pentium4"
mtune = "generic"
extra_flags = "  -mfpmath=sse   -malign-data=cacheline "
llvm_cpu = "pentium4"
)toml";

/// @brief Writes a text file, creating its directory.
/// @param path File to write.
/// @param text Content.
/// @throws std::runtime_error If the file cannot be written.
void write_text(const std::filesystem::path &path, std::string_view text)
{
    std::filesystem::create_directories(path.parent_path());
    std::ofstream file(path, std::ios::binary | std::ios::trunc);
    file << text;
    file.close();
    if (!file)
        throw std::runtime_error("cannot write " + path.string());
}

/// @brief Tells whether a text contains a fragment.
/// @param text Text to search.
/// @param fragment Text to find.
/// @return True when @p fragment occurs in @p text.
/// @throws None.
bool contains(std::string_view text, std::string_view fragment)
{
    return text.find(fragment) != std::string_view::npos;
}

/// @brief Runs a function that should throw and returns its message.
/// @param function Function to run.
/// @return The exception's message, or an empty string when nothing was thrown.
/// @throws Nothing but what the function throws that is not a std::exception.
template <typename Function>
std::string thrown_message(Function &&function)
{
    try
    {
        std::forward<Function>(function)();
    }
    catch (const std::exception &error)
    {
        return error.what();
    }
    return {};
}

/// @brief Describes a refused preset file whose error is not the expected one.
/// @param expected Text the error should contain.
/// @param message Error reported, or an empty string when nothing was thrown.
/// @return Message for a failed check.
/// @throws std::bad_alloc If memory runs out.
std::string refusal_mismatch(std::string_view expected, std::string_view message)
{
    return "expected an error naming the entry with '" + std::string(expected) +
           "', got: " + std::string(message);
}

/// @brief Builds a one-entry preset file.
/// @param id Preset ID.
/// @param name Display name.
/// @param archs TOML array of architectures.
/// @param march GCC processor name.
/// @return TOML text.
/// @throws None.
std::string preset_entry(std::string_view id, std::string_view name = "Test CPU",
                         std::string_view archs = R"(["i686"])", std::string_view march = "i686")
{
    return "[[cpu]]\nid = \"" + std::string(id) + "\"\nname = \"" + std::string(name) +
           "\"\narchs = " + std::string(archs) + "\nmarch = \"" + std::string(march) + "\"\n";
}

/// @brief Builds a one-entry preset file from a valid entry with one key changed.
/// @param key Key to change; it is left out when @p value is empty.
/// @param value TOML value for the key.
/// @return TOML text.
/// @throws None.
std::string changed_entry(std::string_view key, std::string_view value)
{
    const std::vector<std::pair<std::string_view, std::string_view>> base = {
        {"id", R"("test-cpu")"},
        {"name", R"("Test CPU")"},
        {"archs", R"(["i686"])"},
        {"march", R"("pentium4")"}};
    std::string text = "[[cpu]]\n";
    bool replaced = false;
    for (const auto &[base_key, base_value] : base)
    {
        const bool changed = base_key == key;
        replaced = replaced || changed;
        const std::string_view written = changed ? value : base_value;
        if (!written.empty())
            text += std::string(base_key) + " = " + std::string(written) + "\n";
    }
    if (!replaced)
        text += std::string(key) + " = " + std::string(value) + "\n";
    return text;
}

/// @brief Returns the machine name of this host, as `uname -m` prints it.
/// @return Machine name, or an empty string when uname fails.
/// @throws None.
std::string host_machine()
{
    struct utsname name{};
    return ::uname(&name) == 0 ? std::string(name.machine) : std::string();
}

/// @brief Checks every key of a preset entry, the optional keys' defaults, and the flags.
/// @throws std::runtime_error If a check fails.
void test_preset_fields()
{
    const alfs::test::TempDir directory("alfs-cpu-presets-fields");
    write_text(directory / "intel.toml", kNorthwood);
    core::CpuPresetCatalog catalog;
    catalog.add_file(directory / "intel.toml", core::CpuPresetOrigin::User);
    require(catalog.presets().size() == 1 && catalog.warnings().empty(),
            "a complete entry loads without warnings");
    const core::CpuPreset *preset = catalog.find("test-northwood");
    require(preset != nullptr, "the preset is found by its ID");
    require(preset->name == "Pentium 4 (Northwood)" && preset->vendor == "Intel" &&
                preset->family == "NetBurst" && preset->year == 2002,
            "the descriptive keys are read");
    require(preset->archs == std::vector<std::string>{"i686"} && preset->isa.size() == 7 &&
                preset->isa.back() == "sse2",
            "the architectures and extensions are read in order");
    require(preset->march == "pentium4" && preset->mtune == "generic" &&
                preset->llvm_cpu == "pentium4",
            "the processor names are read");
    require(preset->extra_flags == "-mfpmath=sse -malign-data=cacheline",
            "extra flags are separated by single spaces");
    require(preset->compiler_flags() ==
                "-march=pentium4 -mtune=generic -mfpmath=sse -malign-data=cacheline",
            "the compiler flags are -march, -mtune, then the extra flags");
    require(preset->supports_arch("i686") && !preset->supports_arch("x86_64"),
            "only the listed architectures are supported");
    require(preset->source == directory / "intel.toml" &&
                preset->origin == core::CpuPresetOrigin::User,
            "the preset remembers its file and origin");
    require(catalog.find("missing") == nullptr, "an unknown ID finds nothing");

    write_text(directory / "minimal.toml",
               "[[cpu]]\nid = \"k6-2\"\nname = \"K6-2\"\narchs = [\"i586\"]\nmarch = \"k6-2\"\n"
               "mtune = \"k6-2\"\nextra_flags = \"-mno-3dnow\\t-m80387\"\n");
    catalog.add_file(directory / "minimal.toml", core::CpuPresetOrigin::Builtin);
    const core::CpuPreset *minimal = catalog.find("k6-2");
    require(minimal != nullptr && minimal->year == 0 && minimal->vendor.empty() &&
                minimal->family.empty() && minimal->isa.empty() && minimal->llvm_cpu.empty(),
            "the optional keys default to empty");
    require(minimal->compiler_flags() == "-march=k6-2 -mno-3dnow -m80387",
            "an -mtune equal to -march is left out and tabs separate flags");
    require(minimal->rust_target_cpu() == "k6-2", "Rust's processor defaults to march");
    core::CpuPreset renamed = *minimal;
    renamed.llvm_cpu = "k6-3";
    require(renamed.rust_target_cpu() == "k6-3", "llvm_cpu names Rust's processor");
    require(catalog.presets().front().id == "test-northwood" &&
                catalog.presets().back().id == "k6-2",
            "presets keep the order of their files");
}

/// @brief Checks that malformed entries and files are refused with their place named,
///        and that a refused file leaves the catalog unchanged.
/// @throws std::runtime_error If a check fails.
void test_rejected_presets()
{
    const alfs::test::TempDir directory("alfs-cpu-presets-rejected");
    const std::filesystem::path file = directory / "bad.toml";
    const std::vector<std::pair<std::string, std::string>> entry_cases = {
        {changed_entry("id", ""), "id '' must be"},
        {changed_entry("id", R"("Pentium")"), "id 'Pentium' must be"},
        {changed_entry("id", R"("-cpu")"), "id '-cpu' must be"},
        {changed_entry("id", "\"" + std::string(65, 'a') + "\""), "must be 1 to 64"},
        {changed_entry("id", "5"), "id must be a string"},
        {changed_entry("name", ""), "name is required"},
        {changed_entry("name", "5"), "name must be a string"},
        {changed_entry("name", R"("Bell\u0007")"), "name must not contain control characters"},
        {changed_entry("year", R"("2002")"), "year must be an integer"},
        {changed_entry("year", "1960"), "year must be an integer from 1970 to 2100"},
        {changed_entry("archs", ""), "archs must name at least one"},
        {changed_entry("archs", "[]"), "archs must name at least one"},
        {changed_entry("archs", R"("i686")"), "archs must be an array of names"},
        {changed_entry("archs", R"([""])"), "archs must be an array of names"},
        {changed_entry("archs", R"(["armv7"])"), "archs entry 'armv7' is not one of"},
        {changed_entry("archs", R"(["i686", "i686"])"), "archs names 'i686' twice"},
        {changed_entry("isa", R"(["SSE2"])"), "isa entry 'SSE2'"},
        {changed_entry("isa", "[1]"), "isa must be an array of names"},
        {changed_entry("march", ""), "march must be a compiler processor name"},
        {changed_entry("march", R"("-march=evil")"), "march must be a compiler processor name"},
        {changed_entry("march", R"("pentium4;id")"), "march must be a compiler processor name"},
        {changed_entry("mtune", R"("Generic")"), "mtune must be a compiler processor name"},
        {changed_entry("llvm_cpu", R"("x86 64")"), "llvm_cpu must be a compiler processor name"},
        {changed_entry("extra_flags", R"("mfpmath=sse")"), "extra_flags word 'mfpmath=sse'"},
        {changed_entry("extra_flags", R"("-O2;id")"), "extra_flags word '-O2;id'"},
        {changed_entry("extra_flags", R"x("-march=$(id)")x"), "extra_flags word '-march=$(id)'"},
        {changed_entry("extra_flags", R"("-")"), "extra_flags word '-'"},
        {changed_entry("extra_flags", R"("-mfpmath=sse\n-O3")"),
         "extra_flags must not contain control characters"}};
    for (const auto &[text, fragment] : entry_cases)
    {
        write_text(file, text);
        core::CpuPresetCatalog catalog;
        const std::string message =
            thrown_message([&] { catalog.add_file(file, core::CpuPresetOrigin::User); });
        require(contains(message, fragment) && contains(message, file.string()) &&
                    contains(message, "[[cpu]] entry 1"),
                refusal_mismatch(fragment, message));
        require(catalog.presets().empty(), "a refused entry adds nothing: " + fragment);
    }

    const std::vector<std::pair<std::string, std::string>> file_cases = {
        {"", "has no [[cpu]] entries"},
        {"cpu = 5\n", "has no [[cpu]] entries"},
        {"cpu = [1]\n", "[[cpu]] entry 1 is not a table"},
        {preset_entry("twice") + preset_entry("twice"), "the ID is defined twice in this file"},
        {"[[cpu]\n", "Unable to read CPU presets"}};
    for (const auto &[text, fragment] : file_cases)
    {
        write_text(file, text);
        core::CpuPresetCatalog catalog;
        const std::string message =
            thrown_message([&] { catalog.add_file(file, core::CpuPresetOrigin::User); });
        require(contains(message, fragment), refusal_mismatch(fragment, message));
    }
    write_text(file, "[[cpu]\n");
    core::CpuPresetCatalog parse_catalog;
    require(
        contains(thrown_message([&] { parse_catalog.add_file(file, core::CpuPresetOrigin::User); }),
                 "(line 1)"),
        "a TOML error names its line");

    core::CpuPresetCatalog catalog;
    write_text(directory / "good.toml", preset_entry("keep"));
    catalog.add_file(directory / "good.toml", core::CpuPresetOrigin::User);
    write_text(file, preset_entry("new-one") + changed_entry("march", R"("bad name")"));
    require(!thrown_message([&] { catalog.add_file(file, core::CpuPresetOrigin::User); }).empty(),
            "a file with one bad entry is refused");
    require(catalog.presets().size() == 1 && catalog.find("new-one") == nullptr,
            "a refused file adds none of its entries");
}

/// @brief Checks directories, duplicate IDs, user presets replacing shipped ones, and the
///        warnings about unknown keys.
/// @throws std::runtime_error If a check fails.
void test_catalog_merging()
{
    const alfs::test::TempDir directory("alfs-cpu-presets-merge");
    write_text(directory / "shipped" / "b.toml", preset_entry("beta"));
    write_text(directory / "shipped" / "a.toml", preset_entry("alpha") + preset_entry("gamma"));
    write_text(directory / "shipped" / "notes.txt", "not a preset");
    std::filesystem::create_directories(directory / "shipped" / "folder.toml");
    core::CpuPresetCatalog catalog;
    catalog.add_path(directory / "shipped", core::CpuPresetOrigin::Builtin);
    std::vector<std::string> ids;
    for (const core::CpuPreset &preset : catalog.presets())
        ids.push_back(preset.id);
    require(ids == std::vector<std::string>{"alpha", "gamma", "beta"},
            "a directory's .toml files are read in name order, other entries skipped");

    write_text(directory / "again.toml", preset_entry("alpha"));
    const std::string duplicate = thrown_message(
        [&] { catalog.add_file(directory / "again.toml", core::CpuPresetOrigin::Builtin); });
    require(contains(duplicate, "already defined in") &&
                contains(duplicate, (directory / "shipped" / "a.toml").string()),
            "a shipped ID defined twice is refused: " + duplicate);

    write_text(directory / "user" / "alpha.toml",
               preset_entry("alpha", "User Alpha", R"(["x86_64", "i686"])", "k8"));
    catalog.add_path(directory / "user" / "alpha.toml", core::CpuPresetOrigin::User);
    const core::CpuPreset *alpha = catalog.find("alpha");
    require(alpha != nullptr && alpha->name == "User Alpha" &&
                alpha->origin == core::CpuPresetOrigin::User && alpha->march == "k8",
            "a user preset replaces the shipped one with its ID");
    require(catalog.presets().front().id == "alpha" && catalog.presets().size() == 3,
            "the replaced preset keeps its place");
    require(std::ranges::any_of(catalog.warnings(), [](const std::string &warning)
                                { return contains(warning, "replaces the shipped one"); }),
            "replacing a shipped preset is reported");

    write_text(directory / "second-user.toml", preset_entry("alpha"));
    require(
        contains(
            thrown_message(
                [&]
                { catalog.add_file(directory / "second-user.toml", core::CpuPresetOrigin::User); }),
            "already defined in"),
        "two user presets with one ID are refused");

    write_text(directory / "extra.toml",
               "colour = \"blue\"\n" + preset_entry("delta") + "future_key = 1\n");
    catalog.add_file(directory / "extra.toml", core::CpuPresetOrigin::User);
    const auto warned = [&](std::string_view key)
    {
        return std::ranges::any_of(catalog.warnings(), [&](const std::string &warning)
                                   { return contains(warning, key); });
    };
    require(catalog.find("delta") != nullptr && warned("unknown key 'future_key' is ignored") &&
                warned("unknown key 'colour' is ignored"),
            "unknown keys are warned about, not refused");

    const std::string missing = thrown_message(
        [&] { catalog.add_path(directory / "missing", core::CpuPresetOrigin::User); });
    require(contains(missing, "is not a file or directory"),
            "a missing preset path is refused: " + missing);
}

/// @brief Checks the shipped presets: they load without warnings, have the expected IDs, and
///        keep the x86-64 levels cumulative and 64-bit only.
/// @throws std::runtime_error If a check fails.
void test_shipped_presets()
{
    const std::string shipped =
        core::locate_rules_directory(std::string(core::kCpuPresetDirectory));
    require(std::filesystem::path(shipped).is_absolute() && std::filesystem::is_directory(shipped),
            "the shipped preset directory is found: " + shipped);
    require(core::locate_rules_directory("rules/no-such-directory") == "rules/no-such-directory",
            "a missing rules directory is returned as given");
    require(core::locate_rules_directory("rules/cycle_breakers.toml") ==
                "rules/cycle_breakers.toml",
            "a rules file is not taken for a directory");
    for (const auto &entry : std::filesystem::directory_iterator(shipped))
    {
        if (entry.path().extension() != ".toml")
            continue;
        core::CpuPresetCatalog single;
        single.add_file(entry.path(), core::CpuPresetOrigin::Builtin);
        require(single.warnings().empty(), entry.path().string() + " loads without warnings");
    }

    const core::CpuPresetCatalog catalog = core::load_cpu_presets(core::DistroConfig{});
    for (const std::string &warning : catalog.warnings())
        std::cerr << "shipped CPU presets: " << warning << '\n';
    require(catalog.warnings().empty(), "the shipped presets load without warnings");
    for (const std::string_view id : {"x86-64-v1", "x86-64-v2", "x86-64-v3", "x86-64-v4",
                                      "generic-i686-sse2", "generic-i686", "generic-i586"})
    {
        const core::CpuPreset *preset = catalog.find(id);
        require(preset != nullptr && preset->origin == core::CpuPresetOrigin::Builtin,
                std::string(id) + " is shipped");
    }
    const core::CpuPreset *previous = nullptr;
    for (const std::string_view id : {"x86-64-v1", "x86-64-v2", "x86-64-v3", "x86-64-v4"})
    {
        const core::CpuPreset &level = *catalog.find(id);
        // GCC refuses -march=x86-64-v2 and later in 32-bit mode.
        require(level.archs == std::vector<std::string>{"x86_64"},
                std::string(id) + " runs only x86_64");
        if (previous != nullptr)
        {
            require(std::ranges::all_of(previous->isa, [&](const std::string &extension)
                                        { return std::ranges::count(level.isa, extension) == 1; }),
                    std::string(id) + " lists every extension of " + previous->id);
        }
        previous = &level;
    }
    require(catalog.find("generic-i686-sse2")->compiler_flags() == "-march=pentium4 -mtune=generic",
            "the SSE2 class builds for the Pentium 4 and tunes generically");
    require(catalog.find("generic-i586")->archs == std::vector<std::string>{"i586"},
            "the Pentium class runs only i586");
}

/// @brief Checks resolve_target_cpu() and load_cpu_presets() with user paths.
/// @throws std::runtime_error If a check fails.
void test_resolve_target_cpu()
{
    core::DistroConfig config;
    config.target_arch = "x86_64";
    const core::CpuPresetCatalog shipped = core::load_cpu_presets(config);
    require(core::resolve_target_cpu(config, shipped) == nullptr,
            "no target CPU resolves to no preset");
    config.target_cpu = "no-such-cpu";
    require(contains(thrown_message([&] { (void)core::resolve_target_cpu(config, shipped); }),
                     "is not a known CPU preset"),
            "an unknown target CPU is refused");
    config.target_cpu = "generic-i686";
    const std::string mismatch =
        thrown_message([&] { (void)core::resolve_target_cpu(config, shipped); });
    require(contains(mismatch, "does not run target_arch 'x86_64'; it runs i686"),
            "a target CPU that does not run target_arch is refused: " + mismatch);
    config.target_arch = "i686";
    const core::CpuPreset *resolved = core::resolve_target_cpu(config, shipped);
    require(resolved != nullptr && resolved->id == "generic-i686",
            "a supported combination resolves to its preset");

    const alfs::test::TempDir directory("alfs-cpu-presets-user");
    write_text(directory / "mine" / "cpus.toml", preset_entry("my-cpu"));
    config.cpu_preset_paths = {(directory / "mine").string()};
    const core::CpuPresetCatalog with_user = core::load_cpu_presets(config);
    require(with_user.find("my-cpu") != nullptr &&
                with_user.find("my-cpu")->origin == core::CpuPresetOrigin::User &&
                with_user.find("x86-64-v2") != nullptr,
            "user presets are added to the shipped ones");
    config.cpu_preset_paths = {(directory / "missing.toml").string()};
    require(contains(thrown_message([&] { (void)core::load_cpu_presets(config); }),
                     "is not a file or directory"),
            "a missing user preset path is refused");
}

/// @brief Checks how a target CPU changes the flags of each optimization preset.
/// @throws std::runtime_error If a check fails.
void test_optimization_flags()
{
    core::CpuPreset cpu;
    cpu.id = "test-northwood";
    cpu.name = "Pentium 4 (Northwood)";
    cpu.archs = {"i686"};
    cpu.march = "pentium4";
    cpu.mtune = "generic";
    cpu.extra_flags = "-mfpmath=sse";
    core::DistroConfig config;
    config.target_arch = "i686";
    config.target_cpu = cpu.id;

    config.optimize_preset = "safe";
    const core::OptimizationFlags safe = config.effective_optimization_flags(&cpu);
    require(safe.cflags == "-O2 -pipe -march=pentium4 -mtune=generic -mfpmath=sse" &&
                safe.cxxflags == safe.cflags,
            "safe adds the CPU's flags to CFLAGS and CXXFLAGS: " + safe.cflags);
    require(safe.ldflags == "-Wl,-O1,--as-needed", "the CPU does not change LDFLAGS");
    require(safe.rustflags == "-C target-cpu=pentium4 -C opt-level=2",
            "safe gives Rust the CPU: " + safe.rustflags);

    config.optimize_preset = "aggressive";
    cpu.llvm_cpu = "llvm-northwood";
    const core::OptimizationFlags aggressive = config.effective_optimization_flags(&cpu);
    require(aggressive.cflags == "-O3 -pipe -march=pentium4 -mtune=generic -mfpmath=sse",
            "aggressive adds the CPU's flags to -O3: " + aggressive.cflags);
    require(aggressive.rustflags == "-C target-cpu=llvm-northwood -C opt-level=3",
            "Rust gets the LLVM name of the CPU: " + aggressive.rustflags);

    config.optimize_preset = "none";
    const core::OptimizationFlags none = config.effective_optimization_flags(&cpu);
    require(none.cflags.empty() && none.cxxflags.empty() && none.ldflags.empty() &&
                none.rustflags.empty(),
            "none keeps the book's flags even with a CPU");

    config.optimize_preset = "custom";
    config.cflags = "-Os";
    config.rustflags = "-C opt-level=s";
    const core::OptimizationFlags custom = config.effective_optimization_flags(&cpu);
    require(custom.cflags == "-Os" && custom.rustflags == "-C opt-level=s",
            "custom flags are used as written");

    config.optimize_preset = "native";
    require(contains(thrown_message([&] { (void)config.effective_optimization_flags(&cpu); }),
                     "native optimization preset"),
            "native is refused with a target CPU");

    config.optimize_preset = "safe";
    require(!thrown_message([&] { (void)config.effective_optimization_flags(nullptr); }).empty(),
            "a configured target CPU must be passed");
    config.target_cpu = "other-cpu";
    require(contains(thrown_message([&] { (void)config.effective_optimization_flags(&cpu); }),
                     "is not [distro].target_cpu"),
            "a preset other than target_cpu is refused");
    config.target_cpu.clear();
    require(!thrown_message([&] { (void)config.effective_optimization_flags(&cpu); }).empty(),
            "a preset without target_cpu is refused");
}

/// @brief Checks the /proc/cpuinfo flag reader and the missing extension list.
/// @throws std::runtime_error If a check fails.
void test_cpuinfo()
{
    const std::string cpuinfo = "processor\t: 0\n"
                                "vendor_id\t: GenuineIntel\n"
                                "vmx flags\t: vnmi preemption_timer\n"
                                "flags\t\t: fpu tsc cx8 cmov sse sse2\n"
                                "bugs\t\t: spectre_v1\n"
                                "\n"
                                "processor\t: 1\n"
                                "flags\t\t: fpu sse4_2\n";
    const std::set<std::string> flags = core::cpuinfo_flags(cpuinfo);
    require(flags == std::set<std::string>{"fpu", "tsc", "cx8", "cmov", "sse", "sse2"},
            "the first processor's flags line is read, not the vmx flags");
    require(core::cpuinfo_flags("").empty() && core::cpuinfo_flags("flags").empty(),
            "text without a flags line gives no flags");
    core::CpuPreset preset;
    preset.isa = {"fpu", "sse2", "avx2", "sse4_2"};
    require(core::missing_cpu_features(preset, flags) == std::vector<std::string>{"avx2", "sse4_2"},
            "the missing extensions are listed in the preset's order");
    preset.isa.clear();
    require(core::missing_cpu_features(preset, {}).empty(),
            "a preset without extensions runs anywhere");
}

/// @brief Runs alfs-builder and returns its exit status and output.
/// @param arguments Command-line arguments after the program name.
/// @return Result of the run.
/// @throws std::runtime_error If the program cannot be run.
core::SubprocessResult run_builder(const std::vector<std::string> &arguments)
{
    core::SubprocessRequest request;
    request.argv = {ALFS_BUILDER_PATH};
    request.argv.insert(request.argv.end(), arguments.begin(), arguments.end());
    request.timeout = std::chrono::minutes(2);
    return core::run_subprocess(request);
}

/// @brief Checks that `plan` refuses an invalid target CPU before reading any book, and that
///        `build` refuses one this host cannot build (but a dry run does not).
/// @throws std::runtime_error If a check fails.
void test_commands_check_target_cpu()
{
    const alfs::test::TempDir directory("alfs-cpu-presets-cli");
    const std::string config_path = (directory / "distro.toml").string();
    const std::string plan_dir = (directory / "build-plan").string();
    core::DistroConfig config;
    config.lfs_dir = (directory / "no-book").string();
    const auto refused = [&](const std::vector<std::string> &arguments, std::string_view fragment)
    {
        config.save_to_file(config_path);
        const core::SubprocessResult run = run_builder(arguments);
        require(run.exit_code != 0 && contains(run.output, fragment),
                "refused with '" + std::string(fragment) + "': " + run.output);
    };
    const std::vector<std::string> plan = {"plan", "--config", config_path, "--out", plan_dir};
    config.target_cpu = "no-such-cpu";
    refused(plan, "is not a known CPU preset");
    config.target_cpu = "generic-i586";
    config.target_arch = "x86_64";
    refused(plan, "does not run target_arch 'x86_64'");
    config.target_cpu = "x86-64-v1";
    config.optimize_preset = "native";
    refused(plan, "native optimization preset");

    const std::string machine = host_machine();
    const bool host_64 = machine == "x86_64";
    config.optimize_preset = "safe";
    config.target_cpu = host_64 ? "generic-i686" : "x86-64-v1";
    config.target_arch = host_64 ? "i686" : "x86_64";
    const std::vector<std::string> build = {"build",
                                            "--config",
                                            config_path,
                                            "--plan",
                                            plan_dir,
                                            "--rootfs",
                                            (directory / "rootfs").string()};
    const std::string host_refusal = "cannot be built on this " + machine + " host yet";
    refused(build, host_refusal);
    const core::SubprocessResult planned = run_builder(plan);
    require(contains(planned.output, "[WARN] target_arch") &&
                contains(planned.output, host_refusal),
            "plan only warns about a target this host cannot build: " + planned.output);
    std::vector<std::string> dry_run = build;
    dry_run.emplace_back("--dry-run");
    const core::SubprocessResult dry = run_builder(dry_run);
    require(!contains(dry.output, "cannot be built"),
            "a dry run does not check the host: " + dry.output);

    std::ifstream cpuinfo_file("/proc/cpuinfo");
    const std::string cpuinfo((std::istreambuf_iterator<char>(cpuinfo_file)),
                              std::istreambuf_iterator<char>());
    if (!core::is_cpu_preset_arch(machine) || core::cpuinfo_flags(cpuinfo).empty())
    {
        alfs::test::skip_check("a host whose /proc/cpuinfo lists flags of an x86 processor");
        return;
    }
    write_text(directory / "cpus.toml",
               "[[cpu]]\nid = \"test-missing-isa\"\nname = \"Missing extension\"\narchs = [\"" +
                   machine + "\"]\nisa = [\"alfs_missing_extension\"]\nmarch = \"" +
                   (host_64 ? "x86-64" : "i686") + "\"\n");
    config.cpu_preset_paths = {(directory / "cpus.toml").string()};
    config.target_cpu = "test-missing-isa";
    config.target_arch = machine;
    refused(build, "lacks alfs_missing_extension");
}
} // namespace

/// @brief Verifies CPU preset files, the shipped presets, target CPU flags, and the
///        commands' target CPU checks.
///
/// @return Zero when all checks pass, 1 after the first failed check.
/// @throws None.
int main()
{
    try
    {
        test_preset_fields();
        test_rejected_presets();
        test_catalog_merging();
        test_shipped_presets();
        test_resolve_target_cpu();
        test_optimization_flags();
        test_cpuinfo();
        test_commands_check_target_cpu();
    }
    catch (const std::exception &error)
    {
        std::cerr << "FAILED: " << error.what() << '\n';
        return 1;
    }
    std::cout << "All CPU preset tests passed!\n";
    return 0;
}
