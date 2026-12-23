#include "alfs/core/ArchRules.hpp"
#include "alfs/core/BookSource.hpp"
#include "alfs/core/BuildPlan.hpp"
#include "alfs/core/BuildStep.hpp"
#include "alfs/core/Config.hpp"
#include "alfs/core/CpuPreset.hpp"
#include "alfs/core/ExecContext.hpp"
#include "alfs/core/PackageNode.hpp"
#include "alfs/parser/DependencyResolver.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <exception>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <iostream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "TestSupport.hpp"
#include "TestTempDir.hpp"

namespace
{
namespace core = alfs::core;
using alfs::test::require;

/// @brief The shipped arch rules.
const std::filesystem::path kShippedRules =
    std::filesystem::path(ALFS_SOURCE_DIR) / "rules" / "arch_rules.toml";

/// @brief The book's machine check before GCC's configure, as LFS writes it.
constexpr std::string_view kGccMachineCheck =
    "case $(uname -m) in\n  x86_64)\n    sed -e '/m64=/s/lib64/lib/' -i.orig "
    "gcc/config/i386/t-linux64\n ;;\nesac";

/// @brief Tells whether a text holds a fragment.
/// @param text Text to search.
/// @param fragment Text to find.
/// @return True when @p fragment occurs in @p text.
/// @throws None.
bool contains(std::string_view text, std::string_view fragment)
{
    return text.find(fragment) != std::string_view::npos;
}

/// @brief Counts the occurrences of a fragment.
/// @param text Text to search.
/// @param fragment Non-empty text to count.
/// @return Number of non-overlapping occurrences.
/// @throws None.
std::size_t occurrences(std::string_view text, std::string_view fragment)
{
    std::size_t count = 0;
    for (std::size_t at = text.find(fragment); at != std::string_view::npos;
         at = text.find(fragment, at + fragment.size()))
        ++count;
    return count;
}

/// @brief Expects a call to throw an exception whose message holds a fragment.
/// @tparam Exception Exception type the call must throw.
/// @param call Code to run.
/// @param fragment Text the message must hold.
/// @param what Description of the check.
/// @throws std::runtime_error If the call does not throw or the message lacks @p fragment.
template <typename Exception = std::runtime_error>
void require_throws(const std::function<void()> &call, std::string_view fragment,
                    std::string_view what)
{
    try
    {
        call();
    }
    catch (const Exception &error)
    {
        require(contains(error.what(), fragment), std::string(what) + ": " + error.what());
        return;
    }
    require(false, std::string(what) + " throws");
}

/// @brief Writes a text file.
/// @param path File to write.
/// @param text Content.
/// @throws std::runtime_error If the file cannot be written.
void write_text(const std::filesystem::path &path, std::string_view text)
{
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    output << text;
    if (!output.flush())
        throw std::runtime_error("cannot write " + path.string());
}

/// @brief Makes a package node with one step.
/// @param id Node ID.
/// @param context Where the commands run.
/// @param commands Commands of the step.
/// @return The node.
/// @throws std::bad_alloc If the node cannot be allocated.
core::PackageNode make_node(std::string id, core::ExecContext context,
                            std::vector<std::string> commands)
{
    core::PackageNode node;
    node.node_id = std::move(id);
    node.xml_id = node.node_id.substr(node.node_id.find(':') + 1);
    node.book = node.node_id.starts_with("blfs:") ? core::BookSource::BLFS : core::BookSource::LFS;
    node.context = context;
    core::BuildStep step;
    step.commands = std::move(commands);
    node.steps.push_back(std::move(step));
    return node;
}

/// @brief Makes a plan with the LFS packages the shipped rules change.
/// @return Plan with GCC pass 1, GMP, libffi, and the final GCC in that order.
/// @throws std::bad_alloc If the plan cannot be allocated.
core::BuildPlan sample_plan()
{
    core::BuildPlan plan;
    const auto add = [&plan](core::PackageNode node)
    {
        plan.execution_order.push_back(node.node_id);
        plan.nodes.emplace(node.node_id, std::move(node));
    };
    add(make_node("lfs:ch-tools-gcc-pass1", core::ExecContext::HostCrossUser,
                  {std::string(kGccMachineCheck), "mkdir -v build\ncd build",
                   "../configure --target=$LFS_TGT \\\n    --prefix=$LFS/tools \\\n"
                   "    --disable-multilib"}));
    add(make_node("lfs:ch-system-gmp", core::ExecContext::ChrootRoot,
                  {"sed -i '/long long t1;/,+1s/()/(...)/' configure",
                   "./configure --prefix=/usr --enable-cxx"}));
    add(make_node("lfs:ch-system-libffi", core::ExecContext::ChrootRoot,
                  {"./configure --prefix=/usr \\\n            --disable-static \\\n"
                   "            --with-gcc-arch=native"}));
    add(make_node(
        "lfs:ch-system-gcc", core::ExecContext::ChrootRoot,
        {std::string(kGccMachineCheck), "../configure --prefix=/usr --disable-multilib"}));
    return plan;
}

/// @brief Returns a command of a planned package.
/// @param plan Plan holding the package.
/// @param id Node ID.
/// @param index Command index in the first step.
/// @return A copy of the command.
/// @throws std::out_of_range If the package or command does not exist.
std::string command_of(const core::BuildPlan &plan, const std::string &id, std::size_t index)
{
    return plan.nodes.at(id).steps.at(0).commands.at(index);
}

/// @brief Makes a CPU preset by hand.
/// @param id Preset ID.
/// @param march GCC `-march`.
/// @param mtune GCC `-mtune`; may be empty.
/// @param archs Target architectures.
/// @return The preset.
/// @throws std::bad_alloc If the preset cannot be allocated.
core::CpuPreset make_cpu(std::string id, std::string march, std::string mtune,
                         std::vector<std::string> archs)
{
    core::CpuPreset cpu;
    cpu.id = std::move(id);
    cpu.name = cpu.id;
    cpu.march = std::move(march);
    cpu.mtune = std::move(mtune);
    cpu.archs = std::move(archs);
    return cpu;
}

/// @brief Loads the shipped CPU presets.
/// @return Catalog of `rules/cpu_presets/`.
/// @throws std::runtime_error If a preset file cannot be read.
core::CpuPresetCatalog shipped_presets()
{
    core::CpuPresetCatalog catalog;
    catalog.add_path(std::filesystem::path(ALFS_SOURCE_DIR) / "rules" / "cpu_presets",
                     core::CpuPresetOrigin::Builtin);
    return catalog;
}

/// @brief Describes a plan for a shipped CPU preset.
/// @param presets Shipped presets.
/// @param id Preset ID.
/// @param arch Target architecture.
/// @return The arch target, with the preset's features.
/// @throws std::runtime_error If the preset does not exist.
core::ArchTarget shipped_target(const core::CpuPresetCatalog &presets, std::string_view id,
                                std::string_view arch)
{
    const core::CpuPreset *cpu = presets.find(id);
    require(cpu != nullptr, "the shipped preset " + std::string(id) + " exists");
    return core::make_arch_target(arch, cpu);
}

/// @brief Checks which profile and architecture pairs can be planned.
/// @throws std::runtime_error If a check fails.
void test_target_arch_problem()
{
    for (const std::string_view profile : {"lfs", "blfs-lfs", "slfs-lfs"})
    {
        for (const std::string_view arch : {"x86_64", "i686", "i586"})
        {
            require(core::target_arch_problem(profile, arch).empty(),
                    std::string(profile) + " builds for " + std::string(arch));
        }
    }
    for (const std::string_view profile : {"mlfs", "glfs", "blfs-mlfs", "slfs-mlfs"})
    {
        require(core::target_arch_problem(profile, "x86_64").empty(),
                std::string(profile) + " builds for x86_64");
        for (const std::string_view arch : {"i686", "i586"})
        {
            require(contains(core::target_arch_problem(profile, arch),
                             "needs a profile on the LFS base book"),
                    std::string(profile) + " refuses " + std::string(arch));
        }
    }
    for (const std::string_view arch : {"aarch64", "i386", "x86-64", ""})
    {
        require(contains(core::target_arch_problem("lfs", arch), "is not supported"),
                "target_arch '" + std::string(arch) + "' is refused");
    }
}

/// @brief Checks where the machine name is replaced and where the text stays as written.
/// @throws std::runtime_error If a check fails.
void test_replace_machine_name()
{
    const auto replaced = [](std::string_view text)
    {
        return core::replace_machine_name(text, "i686");
    };
    const auto kept = [&](std::string_view text, std::string_view what)
    {
        require(replaced(text) == text, std::string(what) + " stays as written");
    };

    require(replaced(kGccMachineCheck).starts_with("case i686 in\n  x86_64)"),
            "a case on the machine name tests the target");
    require(replaced("LFS_TGT=$(uname -m)-lfs-linux-gnu") == "LFS_TGT=i686-lfs-linux-gnu",
            "the target triplet gets the target architecture");
    require(replaced("echo `uname -m`") == "echo i686", "a backquoted query is replaced");
    require(replaced("echo $(uname -m) $(uname -m)") == "echo i686 i686",
            "every query is replaced");
    require(replaced("echo \"host: $(uname -m)\"") == "echo \"host: i686\"",
            "double quotes still run the substitution");
    require(replaced("echo 'a'\"$(uname -m)\"") == "echo 'a'\"i686\"",
            "double quotes after a single-quoted string run the substitution");
    require(replaced("x=$(echo $(uname -m))") == "x=$(echo i686)",
            "a nested substitution is replaced");
    kept("echo '$(uname -m)'", "a single-quoted query");
    kept("echo \"a\"'$(uname -m)'", "a single-quoted query after a double-quoted string");
    kept("echo \\$(uname -m)", "an escaped query");
    kept("echo \"\\$(uname -m)\"", "an escaped query in double quotes");
    kept("echo \"it's\" # case $(uname -m) in", "a commented query");
    kept("cat > f << \"EOF\"\ncase $(uname -m) in\nEOF", "a query in a here-document");
    kept("uname -m", "a plain call");
    kept("make ARCH=$(uname -r)", "a command without the query");
}

/// @brief Checks that malformed rule files are refused with the rule named.
/// @throws std::runtime_error If a check fails.
void test_rejected_rules()
{
    const alfs::test::TempDir directory("alfs-arch-rules");
    const std::filesystem::path file = directory / "arch_rules.toml";
    const auto rejected = [&](std::string_view text, std::string_view fragment)
    {
        write_text(file, text);
        require_throws([&] { (void)core::ArchRules::load_from_file(file); }, fragment,
                       "the rules '" + std::string(text) + "' are refused");
    };
    const std::string gcc = "[[configure]]\npackages = [\"lfs:ch-system-gcc\"]\n";
    rejected("other = 1\n", "unknown key 'other'");
    rejected(gcc + "flags = [\"--a\"]\nextra = 1\n", "[[configure]] 1: unknown key 'extra'");
    rejected("[[configure]]\nflags = [\"--a\"]\n", "packages must be a non-empty array");
    rejected("[[configure]]\npackages = [\"gcc\"]\nflags = [\"--a\"]\n",
             "is not a package node ID");
    rejected(gcc + "flags = []\n", "flags must be a non-empty array");
    rejected(gcc + "flags = [\"\"]\n", "flags must be a non-empty array");
    rejected(gcc + "flags = [\"--with-arch={cpu}\"]\n", "unknown placeholder");
    rejected(gcc + "flags = [\"--with-arch={march\"]\n", "unbalanced brace");
    rejected(gcc + "flags = [\"--with-arch=march}\"]\n", "unbalanced brace");
    rejected(gcc + "flags = [\"--a\"]\n" + gcc + "flags = [1]\n", "[[configure]] 2: flags");
    rejected(gcc + "archs = [\"arm64\"]\nflags = [\"--a\"]\n",
             "[[configure]] 1: archs entry 'arm64'");
    rejected(gcc + "archs = []\nflags = [\"--a\"]\n", "archs must be a non-empty array");
    rejected("[[replace]]\npackages = [\"lfs:ch-system-libffi\"]\narchs = [\"i386\"]\n"
             "old = \"a\"\nnew = \"b\"\n",
             "[[replace]] 1: archs entry 'i386'");
    rejected("[[replace]]\npackages = [\"lfs:ch-system-libffi\"]\nold = \"native\"\n",
             "new must be a string");
    rejected("[[replace]]\npackages = [\"lfs:ch-system-libffi\"]\nold = \"\"\nnew = \"x\"\n",
             "old must be a non-empty string");
    rejected("[[replace]]\npackages = [\"lfs:ch-system-libffi\"]\nold = \"a\"\nnew = \"{x}\"\n",
             "unknown placeholder");
    const std::string java = "[[only]]\npackages = [\"blfs:java\"]\n";
    rejected(java + "archs = [\"arm64\"]\nreason = \"r\"\n", "archs entry 'arm64'");
    rejected(java + "archs = [\"x86_64\"]\n", "reason must be a non-empty string");
    rejected("[[only]]\npackage = \"blfs:java\"\narchs = [\"x86_64\"]\nreason = \"r\"\n",
             "[[only]] 1: unknown key 'package'");
    rejected(gcc + "isa = []\nflags = [\"--a\"]\n", "isa must be a non-empty array");
    rejected(gcc + "isa = [\"SSE2\"]\nflags = [\"--a\"]\n",
             "[[configure]] 1: isa entry 'SSE2' must be named like the flags of /proc/cpuinfo");
    rejected("[[replace]]\npackages = [\"lfs:ch-system-libffi\"]\nlacks_isa = [\"sse 2\"]\n"
             "old = \"a\"\nnew = \"b\"\n",
             "[[replace]] 1: lacks_isa entry 'sse 2'");
    rejected(java + "reason = \"r\"\n",
             "[[only]] 1: name the architectures (archs) or the processor features (isa)");
    rejected(java + "isa = [\"\"]\nreason = \"r\"\n", "isa must be a non-empty array");
    rejected(java + "lacks_isa = [\"sse2\"]\nreason = \"r\"\n",
             "[[only]] 1: unknown key 'lacks_isa'");
    rejected("configure = 1\n", "must be written as [[configure]] tables");
    rejected("gcc_configure_names = 1\n", "[gcc_configure_names] must be a table");
    rejected("[gcc_configure_names]\nraptorlake = \"\"\n", "must name a processor");
    rejected("[[configure]\n", "Unable to read arch rules");

    const core::ArchRules none = core::ArchRules::load_from_file(directory / "missing.toml");
    core::BuildPlan plan = sample_plan();
    const core::BuildPlan original = plan;
    none.apply(plan, core::make_arch_target("i686", nullptr));
    require(none.unsupported_reason("blfs:java", core::make_arch_target("i686", nullptr)).empty(),
            "a missing rules file restricts no package");
    require(plan.nodes.at("lfs:ch-system-gcc").steps[0].commands ==
                original.nodes.at("lfs:ch-system-gcc").steps[0].commands,
            "a missing rules file adds no flags");
    require(command_of(plan, "lfs:ch-tools-gcc-pass1", 0).starts_with("case i686 in"),
            "the machine name is replaced without rules too");
}

/// @brief Checks the shipped rules on a 32-bit target without a preset and on x86_64 without
///        one, where nothing changes.
/// @throws std::runtime_error If a check fails.
void test_shipped_rules_without_cpu()
{
    const core::ArchRules rules = core::ArchRules::load_from_file(kShippedRules);
    core::BuildPlan plan = sample_plan();
    const core::BuildPlan original = plan;
    const core::ArchTarget x86_64 = core::make_arch_target("x86_64", nullptr);
    require(!x86_64.is_cross(), "x86_64 without a target CPU is built as the books describe");
    rules.apply(plan, x86_64);
    for (const std::string &id : original.execution_order)
    {
        require(plan.nodes.at(id).steps[0].commands == original.nodes.at(id).steps[0].commands,
                id + " is unchanged for x86_64 without a target CPU");
    }

    const core::ArchTarget i686 = core::make_arch_target("i686", nullptr);
    require(i686.is_cross() && i686.march == "i686" && i686.mtune.empty(),
            "a 32-bit target without a preset uses its architecture as -march");
    rules.apply(plan, i686);
    rules.apply(plan, i686);
    require(command_of(plan, "lfs:ch-tools-gcc-pass1", 0).starts_with("case i686 in"),
            "the build host's GCC pass 1 tests the target architecture");
    require(command_of(plan, "lfs:ch-system-gcc", 0) == kGccMachineCheck,
            "a chroot command keeps $(uname -m)");
    for (const std::string id : {"lfs:ch-tools-gcc-pass1", "lfs:ch-system-gcc"})
    {
        const std::string configure = command_of(plan, id, id.ends_with("pass1") ? 2 : 1);
        require(occurrences(configure, "--with-arch-32=i686") == 1,
                std::format("{} defaults to the target architecture once: {}", id, configure));
        require(!contains(configure, "--with-arch="),
                id + " keeps GCC's default for 64-bit code (GRUB's 64-bit UEFI build)");
        require(!contains(configure, "--with-tune"), id + " has no tuning without a preset");
    }
    require(command_of(plan, "lfs:ch-tools-gcc-pass1", 2)
                    .ends_with("--disable-multilib \\\n"
                               "    --with-arch-32=i686") ||
                contains(command_of(plan, "lfs:ch-tools-gcc-pass1", 2),
                         "--disable-multilib --with-arch-32=i686"),
            "the flag joins the configure call: " + command_of(plan, "lfs:ch-tools-gcc-pass1", 2));
    require(command_of(plan, "lfs:ch-system-gmp", 0) ==
                original.nodes.at("lfs:ch-system-gmp").steps[0].commands[0],
            "GMP's sed command is not a configure call");
    require(contains(command_of(plan, "lfs:ch-system-gmp", 1), "--host=none-linux-gnu"),
            "GMP is built for every processor");
    const std::string libffi = command_of(plan, "lfs:ch-system-libffi", 0);
    require(contains(libffi, "--with-gcc-arch=i686") && !contains(libffi, "native"),
            "libffi is built for the target: " + libffi);
    require(plan.warnings.empty(), "the shipped rules match the sample commands");
}

/// @brief Checks the shipped rules with CPU presets: GCC's configure names and the tuning.
/// @throws std::runtime_error If a check fails.
void test_shipped_rules_with_cpu()
{
    const core::ArchRules rules = core::ArchRules::load_from_file(kShippedRules);
    const core::CpuPreset raptor =
        make_cpu("intel-raptorlake", "raptorlake", "", {"x86_64", "i686"});
    core::BuildPlan plan = sample_plan();
    const core::ArchTarget x86_64 = core::make_arch_target("x86_64", &raptor);
    require(x86_64.is_cross() && x86_64.cpu == "intel-raptorlake",
            "an x86_64 plan with a target CPU applies the rules");
    rules.apply(plan, x86_64);
    require(command_of(plan, "lfs:ch-tools-gcc-pass1", 0) == kGccMachineCheck,
            "an x86_64 target keeps the host's machine name");
    require(contains(command_of(plan, "lfs:ch-system-gcc", 1), "--with-arch=alderlake") &&
                !contains(command_of(plan, "lfs:ch-system-gcc", 1), "raptorlake"),
            "GCC's configure gets the name it takes: " + command_of(plan, "lfs:ch-system-gcc", 1));
    require(!contains(command_of(plan, "lfs:ch-system-gcc", 1), "--with-arch-32"),
            "an x86_64 target sets GCC's default for every mode, not only for 32-bit code");
    require(contains(command_of(plan, "lfs:ch-system-libffi", 0), "--with-gcc-arch=raptorlake"),
            "libffi gets the preset's -march");

    const core::CpuPreset yonah = make_cpu("intel-core-yonah", "prescott", "pentium-m", {"i686"});
    core::BuildPlan tuned = sample_plan();
    rules.apply(tuned, core::make_arch_target("i686", &yonah));
    require(contains(command_of(tuned, "lfs:ch-tools-gcc-pass1", 2),
                     "--with-arch-32=prescott --with-tune-32=pentium-m"),
            "GCC is tuned like the preset: " + command_of(tuned, "lfs:ch-tools-gcc-pass1", 2));

    core::BuildPlan changed = sample_plan();
    changed.nodes.at("lfs:ch-system-libffi").steps[0].commands = {"./configure --prefix=/usr"};
    changed.nodes.at("lfs:ch-system-gcc").steps[0].commands = {"make"};
    rules.apply(changed, core::make_arch_target("i686", nullptr));
    const auto warned = [&](std::string_view fragment)
    {
        return std::ranges::any_of(changed.warnings, [&](const std::string &warning)
                                   { return contains(warning, fragment); });
    };
    require(warned("lfs:ch-system-libffi has no '--with-gcc-arch=native' to replace"),
            "a replacement the book no longer needs is reported");
    require(warned("lfs:ch-system-gcc has no ./configure call for --with-arch-32=i686"),
            "a configure rule without a configure call is reported");
}

/// @brief Checks placeholders, replacements, and rules for some target architectures
///        (`archs`) of rules files written for the test.
/// @throws std::runtime_error If a check fails.
void test_custom_rules()
{
    const alfs::test::TempDir directory("alfs-arch-rules-custom");
    const std::filesystem::path file = directory / "arch_rules.toml";
    write_text(file, "[[configure]]\npackages = [\"lfs:pkg\"]\n"
                     "flags = [\"--build-arch={arch}\", \"--tune={mtune}\"]\n"
                     "[[replace]]\npackages = [\"lfs:pkg\"]\nold = \"@CPU@\"\nnew = \"{march}\"\n"
                     "[[replace]]\npackages = [\"lfs:pkg\"]\nold = \"@TUNE@\"\n"
                     "new = \"{gcc_mtune}\"\n");
    const core::ArchRules rules = core::ArchRules::load_from_file(file);
    core::BuildPlan plan;
    plan.execution_order = {"lfs:pkg"};
    plan.nodes.emplace("lfs:pkg",
                       make_node("lfs:pkg", core::ExecContext::ChrootRoot,
                                 {"./configure --cpu=@CPU@ --tune=@TUNE@", "echo @CPU@ @CPU@"}));
    rules.apply(plan, core::make_arch_target("i586", nullptr));
    require(command_of(plan, "lfs:pkg", 0) == "./configure --cpu=i586 --tune=@TUNE@ "
                                              "--build-arch=i586",
            "flags without a value are left out: " + command_of(plan, "lfs:pkg", 0));
    require(command_of(plan, "lfs:pkg", 1) == "echo i586 i586", "every occurrence is replaced");
    require(plan.warnings.empty(), "a replacement without a value is no warning");

    write_text(file, "[[configure]]\npackages = [\"lfs:pkg\"]\narchs = [\"x86_64\"]\n"
                     "flags = [\"--sixty-four\"]\n"
                     "[[configure]]\npackages = [\"lfs:pkg\"]\narchs = [\"i586\", \"i686\"]\n"
                     "flags = [\"--thirty-two={arch}\"]\n"
                     "[[replace]]\npackages = [\"lfs:pkg\"]\narchs = [\"i686\"]\n"
                     "old = \"@I686@\"\nnew = \"pentiumpro\"\n");
    const core::ArchRules per_arch = core::ArchRules::load_from_file(file);
    const auto planned = [&](const core::ArchTarget &target)
    {
        core::BuildPlan result;
        result.execution_order = {"lfs:pkg"};
        result.nodes.emplace("lfs:pkg", make_node("lfs:pkg", core::ExecContext::ChrootRoot,
                                                  {"./configure", "echo @I686@"}));
        per_arch.apply(result, target);
        return result;
    };
    const core::BuildPlan i586 = planned(core::make_arch_target("i586", nullptr));
    require(command_of(i586, "lfs:pkg", 0) == "./configure --thirty-two=i586",
            "only the rules for the target's architecture add flags: " +
                command_of(i586, "lfs:pkg", 0));
    require(command_of(i586, "lfs:pkg", 1) == "echo @I686@" && i586.warnings.empty(),
            "a replacement for another architecture is neither made nor reported");
    const core::BuildPlan i686 = planned(core::make_arch_target("i686", nullptr));
    require(command_of(i686, "lfs:pkg", 0) == "./configure --thirty-two=i686" &&
                command_of(i686, "lfs:pkg", 1) == "echo pentiumpro",
            "the rules naming i686 apply to an i686 target");
    const core::CpuPreset haswell = make_cpu("intel-haswell", "haswell", "", {"x86_64"});
    const core::BuildPlan x86_64 = planned(core::make_arch_target("x86_64", &haswell));
    require(command_of(x86_64, "lfs:pkg", 0) == "./configure --sixty-four" &&
                command_of(x86_64, "lfs:pkg", 1) == "echo @I686@",
            "an x86_64 target gets only the x86_64 rule: " + command_of(x86_64, "lfs:pkg", 0));
}

/// @brief Makes the packages of the resolver checks: one LFS package that runs on the build
///        host and BLFS packages around Java.
///
/// @details `blfs:viewer` recommends `blfs:openjdk` directly, `blfs:apache-ant`, which
/// requires it, and the required cycle of `blfs:cycle-a` and `blfs:cycle-b`, which
/// needs it through `blfs:cycle-c`. `blfs:cycle-a` is recommended first, so
/// `blfs:cycle-b` is first asked while `blfs:cycle-a` is still being worked out.
///
/// @return Package nodes as the books would give them.
/// @throws std::bad_alloc If the nodes cannot be allocated.
std::vector<core::PackageNode> java_packages()
{
    const core::PackageNode gcc =
        make_node("lfs:ch-tools-gcc-pass1", core::ExecContext::HostCrossUser,
                  {std::string(kGccMachineCheck), "../configure --x"});
    const core::PackageNode java = make_node("blfs:java", core::ExecContext::ChrootRoot, {"true"});
    core::PackageNode openjdk = make_node("blfs:openjdk", core::ExecContext::ChrootRoot, {"true"});
    openjdk.dependencies.required = {"java"};
    core::PackageNode ant = make_node("blfs:apache-ant", core::ExecContext::ChrootRoot, {"true"});
    ant.dependencies.required = {"openjdk"};
    core::PackageNode cycle_a = make_node("blfs:cycle-a", core::ExecContext::ChrootRoot, {"true"});
    cycle_a.dependencies.required = {"cycle-b", "cycle-c"};
    core::PackageNode cycle_b = make_node("blfs:cycle-b", core::ExecContext::ChrootRoot, {"true"});
    cycle_b.dependencies.required = {"cycle-a"};
    core::PackageNode cycle_c = make_node("blfs:cycle-c", core::ExecContext::ChrootRoot, {"true"});
    cycle_c.dependencies.required = {"apache-ant"};
    core::PackageNode viewer = make_node("blfs:viewer", core::ExecContext::ChrootRoot, {"true"});
    viewer.dependencies.recommended = {"cycle-a", "cycle-b", "openjdk", "apache-ant"};
    return {gcc, java, openjdk, ant, cycle_a, cycle_b, cycle_c, viewer};
}

/// @brief Tells whether a plan holds a warning.
/// @param plan Resolved plan.
/// @param fragment Text the warning contains.
/// @return True when some warning of @p plan contains @p fragment.
/// @throws None.
bool has_warning(const core::BuildPlan &plan, std::string_view fragment)
{
    return std::ranges::any_of(plan.warnings, [&](const std::string &warning)
                               { return contains(warning, fragment); });
}

/// @brief Checks the resolver's `[[only]]` packages for i686 and the rules it applies.
/// @throws std::runtime_error If a check fails.
void test_resolver_only_packages()
{
    const std::vector<core::PackageNode> packages = java_packages();
    alfs::parser::DependencyResolver resolver;
    resolver.load_arch_rules(kShippedRules);
    core::DistroConfig config;
    config.profile = "blfs-lfs";
    config.target_arch = "i686";
    const auto resolve = [&]
    {
        return resolver.resolve(packages, config);
    };

    config.selected_packages = {"blfs:java"};
    require_throws([&] { (void)resolve(); },
                   "Selected package 'blfs:java' builds only for x86_64, not for target_arch "
                   "i686: the book's binary JDK",
                   "a selected x86_64-only package");
    config.selected_packages = {"blfs:apache-ant"};
    require_throws([&] { (void)resolve(); },
                   "Selected package 'blfs:apache-ant' needs blfs:openjdk, which builds only "
                   "for x86_64",
                   "a required x86_64-only dependency");
    config.selected_packages = {"blfs:cycle-c"};
    require_throws([&] { (void)resolve(); },
                   "Selected package 'blfs:cycle-c' needs blfs:apache-ant, which needs "
                   "blfs:openjdk, which builds only for x86_64",
                   "a chain of required dependencies leading to an x86_64-only package");
    config.selected_packages = {"blfs:viewer"};
    config.include_recommended = true;
    const core::BuildPlan viewer = resolve();
    require(viewer.nodes.contains("blfs:viewer") && !viewer.nodes.contains("blfs:openjdk") &&
                !viewer.nodes.contains("blfs:apache-ant") &&
                !viewer.nodes.contains("blfs:cycle-a") && !viewer.nodes.contains("blfs:cycle-b"),
            "recommended dependencies that are or need x86_64-only packages are left out");
    require(has_warning(viewer, "Not scheduling recommended dependency blfs:openjdk of "
                                "blfs:viewer: it builds only") &&
                has_warning(viewer, "Not scheduling recommended dependency blfs:apache-ant of "
                                    "blfs:viewer: it needs blfs:openjdk, which builds only") &&
                has_warning(viewer, "Not scheduling recommended dependency blfs:cycle-b of "
                                    "blfs:viewer: it needs blfs:cycle-a, which needs "
                                    "blfs:cycle-c, which needs blfs:apache-ant"),
            "the left-out dependencies are reported with the package that stops them");
    require(command_of(viewer, "lfs:ch-tools-gcc-pass1", 0).starts_with("case i686 in") &&
                contains(command_of(viewer, "lfs:ch-tools-gcc-pass1", 1), "--with-arch-32=i686"),
            "resolve() applies the arch rules");
}

/// @brief Checks the resolver's target checks: x86_64, refused profiles and architectures,
///        and the arch target matched against `target_arch` and `target_cpu`.
/// @throws std::runtime_error If a check fails.
void test_resolver_targets()
{
    const std::vector<core::PackageNode> packages = java_packages();
    alfs::parser::DependencyResolver resolver;
    resolver.load_arch_rules(kShippedRules);
    core::DistroConfig config;
    config.profile = "blfs-lfs";
    const auto resolve = [&]
    {
        return resolver.resolve(packages, config);
    };

    config.target_arch = "x86_64";
    config.selected_packages = {"blfs:apache-ant"};
    const core::BuildPlan x86_64 = resolve();
    require(x86_64.nodes.contains("blfs:java") && x86_64.nodes.contains("blfs:openjdk"),
            "x86_64 builds the Java packages");
    require(command_of(x86_64, "lfs:ch-tools-gcc-pass1", 1) == "../configure --x",
            "x86_64 without a target CPU keeps the book's commands");

    config.profile = "blfs-mlfs";
    config.target_arch = "i686";
    require_throws([&] { (void)resolve(); }, "needs a profile on the LFS base book",
                   "a 32-bit target on the MLFS base");
    config.profile = "blfs-lfs";
    config.target_arch = "aarch64";
    require_throws([&] { (void)resolve(); }, "is not supported", "an unknown architecture");

    config.target_arch = "i686";
    config.selected_packages = {"blfs:viewer"};
    config.target_cpu = "intel-pentium4-northwood";
    require_throws<std::invalid_argument>([&] { (void)resolve(); }, "does not match",
                                          "a target CPU without its preset");
    const core::CpuPreset northwood =
        make_cpu("intel-pentium4-northwood", "pentium4", "", {"i686"});
    resolver.set_arch_target(core::make_arch_target("i686", &northwood));
    const core::BuildPlan tuned = resolve();
    require(contains(command_of(tuned, "lfs:ch-tools-gcc-pass1", 1), "--with-arch-32=pentium4"),
            "the preset set with set_arch_target() reaches the plan");
    config.target_cpu.clear();
    require_throws<std::invalid_argument>([&] { (void)resolve(); }, "does not match",
                                          "a preset the configuration does not name");
}

/// @brief Checks the processor features of a target: the architectures' own, which equal
///        the generic presets', and a preset's added to them.
/// @throws std::runtime_error If a check fails.
void test_target_features()
{
    using Features = std::vector<std::string>;
    require(core::architecture_isa("i586") == Features{"fpu", "tsc", "cx8"},
            "an i586 processor is a Pentium");
    require(core::architecture_isa("i686") == Features{"fpu", "tsc", "cx8", "cmov"},
            "an i686 processor is a Pentium Pro");
    require(core::architecture_isa("x86_64") == Features{"fpu", "tsc", "cx8", "cmov", "mmx", "fxsr",
                                                         "sse", "sse2", "syscall", "lm"},
            "every x86_64 processor has SSE2");
    require(core::architecture_isa("aarch64").empty(), "an unknown architecture has no features");
    const core::CpuPresetCatalog presets = shipped_presets();
    const std::array<std::pair<std::string_view, std::string_view>, 3> generic = {
        {{"generic-i586", "i586"}, {"generic-i686", "i686"}, {"x86-64-v1", "x86_64"}}};
    for (const auto &[id, arch] : generic)
    {
        const core::CpuPreset *preset = presets.find(id);
        require(preset != nullptr && preset->isa == core::architecture_isa(arch),
                std::format("the {} preset has the features of every {} processor", id, arch));
    }

    const core::ArchTarget i686 = core::make_arch_target("i686", nullptr);
    require(i686.isa == core::architecture_isa("i686") && i686.has_feature("cmov") &&
                !i686.has_feature("mmx"),
            "a 32-bit target without a preset has its architecture's features");
    const core::ArchTarget pentium3 = shipped_target(presets, "intel-pentium3", "i686");
    require(pentium3.isa == presets.find("intel-pentium3")->isa && pentium3.has_feature("sse") &&
                !pentium3.has_feature("sse2"),
            "a preset's features are the target's, each once");
    core::CpuPreset partial = make_cpu("mine", "pentium4", "", {"i686"});
    partial.isa = {"sse2"};
    const core::ArchTarget mine = core::make_arch_target("i686", &partial);
    require(mine.has_feature("cmov") && mine.has_feature("sse2") && !mine.has_feature("sse"),
            "a preset that names only some features keeps its architecture's");
    require(core::make_arch_target("x86_64", nullptr).has_feature("sse2"),
            "x86_64 without a preset has SSE2");
}

/// @brief Checks rules for some processor features (`isa`, `lacks_isa`) of a rules file
///        written for the test: which targets they change and refuse, and that a second
///        apply inserts nothing more.
/// @throws std::runtime_error If a check fails.
void test_feature_rules()
{
    const alfs::test::TempDir directory("alfs-arch-rules-isa");
    const std::filesystem::path file = directory / "arch_rules.toml";
    write_text(file, "[[configure]]\npackages = [\"blfs:pkg\"]\nlacks_isa = [\"sse2\"]\n"
                     "flags = [\"--no-sse2\"]\n"
                     "[[configure]]\npackages = [\"blfs:pkg\"]\nisa = [\"sse2\"]\n"
                     "flags = [\"--sse2\"]\n"
                     "[[replace]]\npackages = [\"blfs:pkg\"]\nlacks_isa = [\"sse\", \"sse2\"]\n"
                     "old = \"@FP@\"\nnew = \"387\"\n"
                     "[[replace]]\npackages = [\"blfs:pkg\"]\narchs = [\"i686\"]\n"
                     "isa = [\"sse2\"]\nold = \"--with-x\"\nnew = \"--with-x --sse2-math\"\n"
                     "[[only]]\npackages = [\"blfs:needs-sse2\"]\nisa = [\"sse2\"]\n"
                     "reason = \"r\"\n"
                     "[[only]]\npackages = [\"blfs:needs-sse41\"]\narchs = [\"x86_64\"]\n"
                     "isa = [\"sse4_1\"]\nreason = \"s\"\n");
    const core::ArchRules rules = core::ArchRules::load_from_file(file);
    const auto planned = [&](const core::ArchTarget &target)
    {
        core::BuildPlan plan;
        plan.execution_order = {"blfs:pkg"};
        plan.nodes.emplace("blfs:pkg", make_node("blfs:pkg", core::ExecContext::ChrootRoot,
                                                 {"./configure --with-x", "echo @FP@"}));
        rules.apply(plan, target);
        rules.apply(plan, target);
        require(plan.warnings.empty(), "the rules match the commands");
        return plan;
    };
    const core::CpuPresetCatalog presets = shipped_presets();
    const core::ArchTarget pentium3 = shipped_target(presets, "intel-pentium3", "i686");
    const core::ArchTarget northwood = shipped_target(presets, "intel-pentium4-northwood", "i686");
    const core::ArchTarget i686 = core::make_arch_target("i686", nullptr);
    const core::ArchTarget core2 = shipped_target(presets, "intel-core2", "x86_64");
    const core::ArchTarget nehalem = shipped_target(presets, "intel-nehalem", "x86_64");
    const core::ArchTarget x86_64 = core::make_arch_target("x86_64", nullptr);

    for (const core::ArchTarget &target : {pentium3, i686})
    {
        const core::BuildPlan plan = planned(target);
        require(command_of(plan, "blfs:pkg", 0) == "./configure --with-x --no-sse2" &&
                    command_of(plan, "blfs:pkg", 1) == "echo 387",
                "a processor without SSE2 gets the lacks_isa rules: " +
                    command_of(plan, "blfs:pkg", 0));
    }
    require(command_of(planned(northwood), "blfs:pkg", 0) ==
                "./configure --with-x --sse2-math --sse2",
            "a processor with SSE2 gets the isa rules, the inserted text once: " +
                command_of(planned(northwood), "blfs:pkg", 0));
    require(command_of(planned(northwood), "blfs:pkg", 1) == "echo @FP@",
            "a lacks_isa rule needs a missing feature");
    require(command_of(planned(core2), "blfs:pkg", 0) == "./configure --with-x --sse2",
            "x86_64 has SSE2, and a rule for i686 skips it");
    require(command_of(planned(x86_64), "blfs:pkg", 0) == "./configure --with-x",
            "x86_64 without a target CPU keeps the commands");

    require(rules.unsupported_reason("blfs:needs-sse2", pentium3) ==
                "builds only for processors with sse2, not for target_cpu intel-pentium3: r",
            "a preset without a feature is refused: " +
                rules.unsupported_reason("blfs:needs-sse2", pentium3));
    require(rules.unsupported_reason("blfs:needs-sse2", i686) ==
                "builds only for processors with sse2, not for target_arch i686 without a "
                "target_cpu: r",
            "an architecture without a preset is refused");
    require(rules.unsupported_reason("blfs:needs-sse2", northwood).empty() &&
                rules.unsupported_reason("blfs:needs-sse41", nehalem).empty(),
            "processors with the features build the packages");
    require(rules.unsupported_reason("blfs:needs-sse41", northwood) ==
                "builds only for x86_64, not for target_arch i686: s",
            "the architecture is checked first");
    require(rules.unsupported_reason("blfs:needs-sse41", core2) ==
                "builds only for processors with sse4_1, not for target_cpu intel-core2: s",
            "an x86_64 preset without a feature is refused");
    require(rules.unsupported_reason("blfs:needs-sse41", x86_64).empty() &&
                !rules.restricts(x86_64),
            "the build host's processor is not checked");
    require(rules.restricts(pentium3) && rules.restricts(i686) && rules.restricts(core2) &&
                !rules.restricts(nehalem),
            "restricts() names the targets with a refused package");
}

/// @brief Makes a plan with book commands that the shipped rules change for processors
///        without some features.
/// @return Plan with the commands as the books give them, shortened.
/// @throws std::bad_alloc If the plan cannot be allocated.
core::BuildPlan feature_sample_plan()
{
    core::BuildPlan plan;
    const auto add = [&plan](const std::string &id, std::string command)
    {
        plan.execution_order.push_back(id);
        plan.nodes.emplace(id, make_node(id, core::ExecContext::ChrootRoot, {std::move(command)}));
    };
    add("blfs:xapian", "./configure --prefix=/usr    \\\n            --disable-static &&\nmake");
    add("blfs:x264", "./configure --prefix=/usr   \\\n            --enable-shared \\\n"
                     "            --disable-cli   &&\nmake");
    add("blfs:x265",
        "cmake -D CMAKE_INSTALL_PREFIX=/usr \\\n      -D GIT_ARCHETYPE=1           \\\n"
        "      ../source &&\nmake");
    add("blfs:numpy", "pip3 wheel -w dist --no-build-isolation --no-deps --no-cache-dir \\\n"
                      "           -C setup-args=-Dallow-noblas=true $PWD");
    add("blfs:mesa", "meson setup .. --prefix=$XORG_PREFIX \\\n      -D libunwind=disabled    &&\n"
                     "\nninja");
    add("blfs:opencv",
        "cmake -D CMAKE_INSTALL_PREFIX=/usr      \\\n"
        "      -D OPENCV_GENERATE_PKGCONFIG=ON   \\\n      -W no-author  .. &&\nmake");
    add("blfs:spidermonkey", "cat > mozconfig << \"EOF\"\nac_add_options --prefix=/usr\n"
                             "ac_add_options --with-system-zlib\nEOF");
    add("blfs:qt6", "if [ \"$(uname -m)\" == \"i686\" ]; then\n"
                    "    export CXXFLAGS+=\"-DDISABLE_SIMD -DPFFFT_SIMD_DISABLE\"\nfi");
    add("slfs:go", "cd src &&\nCGO_ENABLED=1 GOROOT_FINAL=/opt/go-1.27.3 sh make.bash -v");
    add("slfs:monero",
        "cmake -D CMAKE_INSTALL_PREFIX=/usr \\\n      -D CMAKE_BUILD_TYPE=Release  \\\n"
        "      -D BUILD_GUI_DEPS=ON         \\\n      -G Ninja ..    &&\n\nninja");
    add("slfs:pcsx2", "cmake -D CMAKE_INSTALL_PREFIX=/usr       \\\n"
                      "      -D PACKAGE_MODE=ON                 \\\n      -G Ninja .. &&\nninja");
    return plan;
}

/// @brief Applies rules twice to a sample plan, as a second resolve would.
/// @param rules Rules to apply.
/// @param plan Plan with the commands as the books give them.
/// @param target Processor the plan builds for.
/// @return The changed plan.
/// @throws std::runtime_error If the rules no longer match the sample commands.
core::BuildPlan apply_twice(const core::ArchRules &rules, core::BuildPlan plan,
                            const core::ArchTarget &target)
{
    rules.apply(plan, target);
    rules.apply(plan, target);
    require(plan.warnings.empty(), "the shipped rules match the sample commands for " + target.cpu +
                                       ": " + (plan.warnings.empty() ? "" : plan.warnings.front()));
    return plan;
}

/// @brief Applies the shipped rules twice to the commands of feature_sample_plan().
/// @param rules Shipped rules.
/// @param target Processor the plan builds for.
/// @return The changed plan.
/// @throws std::runtime_error If the rules no longer match the sample commands.
core::BuildPlan plan_features(const core::ArchRules &rules, const core::ArchTarget &target)
{
    return apply_twice(rules, feature_sample_plan(), target);
}

/// @brief Tells whether the command of a sample package holds a fragment exactly once.
/// @param plan Plan from plan_features().
/// @param id Node ID.
/// @param fragment Text to count.
/// @return True for one occurrence.
/// @throws std::out_of_range If the package is not in the plan.
bool holds_once(const core::BuildPlan &plan, const std::string &id, std::string_view fragment)
{
    return occurrences(command_of(plan, id, 0), fragment) == 1;
}

/// @brief Tells whether the command of a sample package is as the book writes it.
/// @param plan Plan from plan_features().
/// @param id Node ID.
/// @return True when the rules left the command alone.
/// @throws std::out_of_range If the package is not in the plan.
bool is_unchanged(const core::BuildPlan &plan, const std::string &id)
{
    return command_of(plan, id, 0) == command_of(feature_sample_plan(), id, 0);
}

/// @brief Checks the shipped rules on the Pentium MMX preset, a processor without SSE.
/// @throws std::runtime_error If a check fails.
void test_shipped_rules_without_sse()
{
    const core::ArchRules rules = core::ArchRules::load_from_file(kShippedRules);
    const core::ArchTarget mmx = shipped_target(shipped_presets(), "intel-pentium-mmx", "i586");
    const core::BuildPlan plan = plan_features(rules, mmx);
    require(
        holds_once(plan, "blfs:x264", "--extra-cflags=-mfpmath=387") &&
            holds_once(plan, "blfs:x264", "--disable-asm") &&
            holds_once(plan, "blfs:xapian", "--disable-sse") &&
            holds_once(plan, "blfs:x265", "-D CMAKE_CXX_FLAGS=\"$CXXFLAGS -march=pentium-mmx\"") &&
            holds_once(plan, "blfs:numpy", "-C setup-args=-Dcpu-baseline=none $PWD") &&
            holds_once(plan, "blfs:mesa", "-D libunwind=disabled -D sse2=false") &&
            holds_once(plan, "blfs:opencv", "-D CPU_BASELINE=DETECT") &&
            holds_once(plan, "slfs:go", "GO386=softfloat CGO_ENABLED=1") &&
            holds_once(plan, "slfs:monero", "-D ARCH=default") &&
            holds_once(plan, "slfs:monero", "-D NO_AES=ON"),
        "a Pentium MMX gets the code for processors without SSE");
    require(command_of(plan, "blfs:qt6", 0) ==
                "if [ \"$(uname -m)\" == \"i586\" ]; then\n"
                "    export CXXFLAGS+=\" -DDISABLE_SIMD -DPFFFT_SIMD_DISABLE\"\nfi",
            "Qt's 32-bit fix runs on i586 and keeps a blank before its flags: " +
                command_of(plan, "blfs:qt6", 0));
    for (const std::string_view id : {"blfs:rust", "blfs:nodejs", "blfs:luajit",
                                      "blfs:spidermonkey", "blfs:firefox", "blfs:webkitgtk"})
    {
        require(rules.unsupported_reason(id, mmx).starts_with(
                    "builds only for processors with sse2, not for target_cpu intel-pentium-mmx"),
                std::string(id) + " needs SSE2: " + rules.unsupported_reason(id, mmx));
    }
    require(rules.unsupported_reason("slfs:m64plus-components", mmx)
                    .starts_with("builds only for processors with sse,") &&
                rules.unsupported_reason("blfs:qtwebengine", mmx)
                    .starts_with("builds only for x86_64, not for target_arch i586"),
            "packages that need SSE or x86_64 are refused");
    require(rules.unsupported_reason("slfs:go", mmx).empty() &&
                rules.unsupported_reason("blfs:fftw", mmx).empty(),
            "a Pentium MMX builds Go, and FFTW, which chooses its code at run time");
    require(rules.unsupported_reason("slfs:go", core::make_arch_target("i586", nullptr))
                .starts_with("builds only for processors with mmx"),
            "Go needs MMX");
}

/// @brief Checks the shipped rules on the Pentium III preset, a processor with SSE but
///        without SSE2.
/// @throws std::runtime_error If a check fails.
void test_shipped_rules_without_sse2()
{
    const core::ArchRules rules = core::ArchRules::load_from_file(kShippedRules);
    const core::ArchTarget pentium3 = shipped_target(shipped_presets(), "intel-pentium3", "i686");
    const core::BuildPlan plan = plan_features(rules, pentium3);
    require(holds_once(plan, "blfs:x264", "--extra-cflags=-mfpmath=387") &&
                !contains(command_of(plan, "blfs:x264", 0), "--disable-asm"),
            "a Pentium III keeps x264's assembly but not its SSE2 floating point");
    require(is_unchanged(plan, "blfs:x265") && holds_once(plan, "blfs:mesa", "-D sse2=false") &&
                holds_once(plan, "slfs:go", "GO386=softfloat") &&
                holds_once(plan, "slfs:monero", "-D NO_AES=ON") &&
                command_of(plan, "blfs:qt6", 0) ==
                    "if [ \"$(uname -m)\" == \"i686\" ]; then\n"
                    "    export CXXFLAGS+=\" -DDISABLE_SIMD -DPFFFT_SIMD_DISABLE\"\nfi",
            "the i686 commands get the SSE2 changes only: " + command_of(plan, "blfs:qt6", 0));
    require(rules.unsupported_reason("blfs:rust", pentium3)
                    .starts_with("builds only for processors with sse2, not for target_cpu "
                                 "intel-pentium3") &&
                rules.unsupported_reason("slfs:m64plus-components", pentium3).empty(),
            "a Pentium III builds no Rust but the plugins that need SSE");
}

/// @brief Checks the shipped rules on processors with SSE2: the Pentium 4 Northwood preset,
///        x86_64 presets, and x86_64 without a preset, where nothing changes.
/// @throws std::runtime_error If a check fails.
void test_shipped_rules_with_sse2()
{
    const core::ArchRules rules = core::ArchRules::load_from_file(kShippedRules);
    const core::CpuPresetCatalog presets = shipped_presets();
    const core::ArchTarget northwood = shipped_target(presets, "intel-pentium4-northwood", "i686");
    const core::BuildPlan p4 = plan_features(rules, northwood);
    require(is_unchanged(p4, "blfs:x264") && is_unchanged(p4, "blfs:xapian") &&
                is_unchanged(p4, "blfs:mesa") && is_unchanged(p4, "slfs:go") &&
                !contains(command_of(p4, "slfs:monero", 0), "NO_AES") &&
                holds_once(p4, "slfs:monero", "-D ARCH=default") &&
                holds_once(p4, "blfs:numpy", "-Dcpu-baseline=none") &&
                holds_once(p4, "blfs:opencv", "-D CPU_BASELINE=DETECT"),
            "a Pentium 4 has SSE2 but not the SSE3 and SSE4.2 of NumPy's and OpenCV's "
            "baselines");
    require(command_of(p4, "blfs:spidermonkey", 0) ==
                "cat > mozconfig << \"EOF\"\nac_add_options --prefix=/usr\n"
                "ac_add_options --with-system-zlib\n"
                "export CXXFLAGS=\"$CXXFLAGS -msse2 -mfpmath=sse\"\nEOF",
            "SpiderMonkey gets the SSE2 flags the book asks for on 32-bit x86, once: " +
                command_of(p4, "blfs:spidermonkey", 0));
    for (const std::string_view id : {"blfs:rust", "blfs:nodejs", "blfs:spidermonkey"})
        require(rules.unsupported_reason(id, northwood).empty(), std::string(id) + " builds");

    const core::ArchTarget v1 = shipped_target(presets, "x86-64-v1", "x86_64");
    const core::BuildPlan x86_64_v1 = plan_features(rules, v1);
    require(holds_once(x86_64_v1, "blfs:numpy", "-Dcpu-baseline=none") &&
                holds_once(x86_64_v1, "slfs:pcsx2", "-D DISABLE_ADVANCE_SIMD=ON") &&
                is_unchanged(x86_64_v1, "blfs:mesa") &&
                is_unchanged(x86_64_v1, "blfs:spidermonkey") &&
                rules.unsupported_reason("slfs:pcsx2", v1)
                    .starts_with("builds only for processors with sse4_1"),
            "an x86_64 processor without SSE4.2 gets NumPy's generic code and no PCSX2");
    const core::BuildPlan x86_64_v2 =
        plan_features(rules, shipped_target(presets, "x86-64-v2", "x86_64"));
    require(is_unchanged(x86_64_v2, "blfs:numpy") && is_unchanged(x86_64_v2, "blfs:opencv"),
            "x86-64-v2 meets NumPy's and OpenCV's baselines");

    const core::ArchTarget host = core::make_arch_target("x86_64", nullptr);
    const core::BuildPlan books = plan_features(rules, host);
    for (const std::string &id : books.execution_order)
        require(is_unchanged(books, id), id + " is unchanged for x86_64 without a target CPU");
    require(!rules.restricts(host), "x86_64 without a target CPU refuses no package");
}

/// @brief The LLVM page's command that writes Clang's configuration files.
constexpr std::string_view kClangConfigCommand =
    "mkdir -pv /etc/clang &&\nfor i in clang clang++; do\n"
    "  echo -fstack-protector-strong > /etc/clang/$i.cfg\ndone";

/// @brief Makes a plan with the commands of the target's compilers and of QEMU that the
///        shipped rules change: the Clang configuration files of the BLFS and GLFS LLVM
///        pages, the configure call of BLFS's GCC, and the QEMU page's emulator choice and
///        link.
/// @return Plan with the commands as the books give them, shortened.
/// @throws std::bad_alloc If the plan cannot be allocated.
core::BuildPlan compiler_sample_plan()
{
    core::BuildPlan plan;
    const auto add = [&plan](const std::string &id, std::vector<std::string> commands)
    {
        plan.execution_order.push_back(id);
        plan.nodes.emplace(id, make_node(id, core::ExecContext::ChrootRoot, std::move(commands)));
    };
    add("blfs:llvm", {std::string(kClangConfigCommand), "mkdir -v llvm/build &&\nninja"});
    add("glfs:llvm", {std::string(kClangConfigCommand), "mkdir build &&\nninja"});
    add("blfs:gcc", {"mkdir build               &&\ncd    build               &&\n\n"
                     "../configure              \\\n    --prefix=/usr         \\\n"
                     "    --disable-multilib    \\\n"
                     "    --enable-languages=c,c++,fortran,go,objc,obj-c++,m2 &&\nmake"});
    add("blfs:qemu", {"if [ $(uname -m) = i686 ]; then\n   QEMU_ARCH=i386-softmmu\nelse\n"
                      "   QEMU_ARCH=x86_64-softmmu\nfi",
                      "ln -sv qemu-system-`uname -m` /usr/bin/qemu"});
    return plan;
}

/// @brief Makes the Clang configuration command the shipped rules give a target.
/// @param march The target's `-march`.
/// @param mtune The target's `-mtune`; empty when `-march` also tunes.
/// @return The LLVM page's command with the triple's configuration file written first.
/// @throws std::bad_alloc If the text cannot be allocated.
std::string clang_config_for(std::string_view march, std::string_view mtune)
{
    std::string command = std::format("mkdir -pv /etc/clang &&\n"
                                      "triple=$(sh llvm/cmake/config.guess) &&\n"
                                      "echo -march={} > /etc/clang/$triple.cfg &&\n",
                                      march);
    if (!mtune.empty())
        command += std::format("echo -mtune={} >> /etc/clang/$triple.cfg &&\n", mtune);
    return command + std::string(kClangConfigCommand.substr(kClangConfigCommand.find("for i")));
}

/// @brief Checks the shipped rules for the target's compilers and QEMU on 32-bit targets:
///        Clang and BLFS's GCC default to the target processor for 32-bit code, and QEMU
///        builds and links its i386 emulator.
/// @throws std::runtime_error If a check fails.
void test_shipped_compiler_rules_32bit()
{
    const core::ArchRules rules = core::ArchRules::load_from_file(kShippedRules);
    const core::CpuPresetCatalog presets = shipped_presets();
    const core::BuildPlan mmx = apply_twice(rules, compiler_sample_plan(),
                                            shipped_target(presets, "intel-pentium-mmx", "i586"));
    require(command_of(mmx, "blfs:llvm", 0) == clang_config_for("pentium-mmx", ""),
            "Clang defaults to the Pentium MMX, written once: " + command_of(mmx, "blfs:llvm", 0));
    const std::string gcc = command_of(mmx, "blfs:gcc", 0);
    require(occurrences(gcc, "--with-arch-32=pentium-mmx") == 1 && !contains(gcc, "--with-arch=") &&
                !contains(gcc, "--with-tune"),
            "BLFS's GCC defaults to the target processor like the book's: " + gcc);
    require(command_of(mmx, "blfs:qemu", 0).starts_with("if [ $(uname -m) = i586 ]; then") &&
                command_of(mmx, "blfs:qemu", 1) == "ln -sv qemu-system-i386 /usr/bin/qemu",
            "QEMU builds its i386 emulator on i586 and links to it");

    const core::BuildPlan pentium3 = apply_twice(rules, compiler_sample_plan(),
                                                 shipped_target(presets, "intel-pentium3", "i686"));
    require(command_of(pentium3, "blfs:llvm", 0) == clang_config_for("pentium3", "") &&
                contains(command_of(pentium3, "blfs:gcc", 0), "--with-arch-32=pentium3"),
            "a Pentium III target's compilers default to it");
    require(command_of(pentium3, "blfs:qemu", 0) ==
                    command_of(compiler_sample_plan(), "blfs:qemu", 0) &&
                command_of(pentium3, "blfs:qemu", 1) == "ln -sv qemu-system-i386 /usr/bin/qemu",
            "QEMU's test already matches i686, but its link needs the emulator's name");

    const core::BuildPlan yonah = apply_twice(rules, compiler_sample_plan(),
                                              shipped_target(presets, "intel-core-yonah", "i686"));
    require(command_of(yonah, "blfs:llvm", 0) == clang_config_for("prescott", "pentium-m") &&
                contains(command_of(yonah, "blfs:gcc", 0),
                         "--with-arch-32=prescott --with-tune-32=pentium-m"),
            "a preset's tuning reaches both compilers: " + command_of(yonah, "blfs:llvm", 0));

    const core::BuildPlan i686 =
        apply_twice(rules, compiler_sample_plan(), core::make_arch_target("i686", nullptr));
    require(command_of(i686, "blfs:llvm", 0) == clang_config_for("i686", "") &&
                contains(command_of(i686, "blfs:gcc", 0), "--with-arch-32=i686"),
            "without a preset the compilers default to the architecture, not to SSE2");
}

/// @brief Checks the shipped rules for the target's compilers and QEMU on x86_64: a
///        preset is the compilers' default, and nothing changes without one.
/// @throws std::runtime_error If a check fails.
void test_shipped_compiler_rules_x86_64()
{
    const core::ArchRules rules = core::ArchRules::load_from_file(kShippedRules);
    const core::CpuPresetCatalog presets = shipped_presets();
    const core::BuildPlan haswell = apply_twice(
        rules, compiler_sample_plan(), shipped_target(presets, "intel-haswell-noavx", "x86_64"));
    for (const std::string id : {"blfs:llvm", "glfs:llvm"})
    {
        require(command_of(haswell, id, 0) == clang_config_for("nehalem", "haswell"),
                "Clang gets the preset's -march and -mtune: " + command_of(haswell, id, 0));
    }
    const std::string gcc = command_of(haswell, "blfs:gcc", 0);
    require(occurrences(gcc, "--with-arch=nehalem --with-tune=haswell") == 1 &&
                !contains(gcc, "-32="),
            "BLFS's GCC on x86_64 sets the default for every mode: " + gcc);
    const core::BuildPlan v3 =
        apply_twice(rules, compiler_sample_plan(), shipped_target(presets, "x86-64-v3", "x86_64"));
    require(command_of(v3, "blfs:llvm", 0) == clang_config_for("x86-64-v3", ""),
            "a preset without tuning writes only -march");
    const core::BuildPlan original = compiler_sample_plan();
    const auto commands = [](const core::BuildPlan &plan, const std::string &id)
    {
        return plan.nodes.at(id).steps.at(0).commands;
    };
    require(commands(haswell, "blfs:qemu") == commands(original, "blfs:qemu") &&
                commands(v3, "blfs:qemu") == commands(original, "blfs:qemu"),
            "QEMU's x86_64 emulator needs no change");

    const core::BuildPlan host =
        apply_twice(rules, compiler_sample_plan(), core::make_arch_target("x86_64", nullptr));
    for (const std::string &id : original.execution_order)
    {
        require(commands(host, id) == commands(original, id),
                id + " is unchanged for x86_64 without a target CPU");
    }
}

/// @brief Makes the packages of the resolver checks around Rust: `blfs:cbindgen` requires
///        `blfs:rust`, and `blfs:viewer` recommends `blfs:cbindgen`.
/// @return Package nodes as the books would give them.
/// @throws std::bad_alloc If the nodes cannot be allocated.
std::vector<core::PackageNode> rust_packages()
{
    const core::PackageNode gcc =
        make_node("lfs:ch-tools-gcc-pass1", core::ExecContext::HostCrossUser,
                  {std::string(kGccMachineCheck), "../configure --x"});
    const core::PackageNode rust = make_node("blfs:rust", core::ExecContext::ChrootRoot, {"true"});
    core::PackageNode cbindgen =
        make_node("blfs:cbindgen", core::ExecContext::ChrootRoot, {"true"});
    cbindgen.dependencies.required = {"rust"};
    core::PackageNode viewer = make_node("blfs:viewer", core::ExecContext::ChrootRoot, {"true"});
    viewer.dependencies.recommended = {"cbindgen"};
    return {gcc, rust, cbindgen, viewer};
}

/// @brief Checks the resolver's packages that need SSE2: refused when selected or
///        required, left out when recommended, and built for a processor with SSE2.
/// @throws std::runtime_error If a check fails.
void test_resolver_feature_packages()
{
    const std::vector<core::PackageNode> packages = rust_packages();
    const core::CpuPresetCatalog presets = shipped_presets();
    alfs::parser::DependencyResolver resolver;
    resolver.load_arch_rules(kShippedRules);
    core::DistroConfig config;
    config.profile = "blfs-lfs";
    config.include_recommended = true;
    const auto use_target = [&](std::string_view arch, std::string_view cpu)
    {
        config.target_arch = std::string(arch);
        config.target_cpu = std::string(cpu);
        resolver.set_arch_target(cpu.empty() ? core::make_arch_target(arch, nullptr)
                                             : shipped_target(presets, cpu, arch));
    };
    const auto resolve = [&]
    {
        return resolver.resolve(packages, config);
    };

    use_target("i686", "intel-pentium3");
    config.selected_packages = {"blfs:rust"};
    require_throws([&] { (void)resolve(); },
                   "Selected package 'blfs:rust' builds only for processors with sse2, not for "
                   "target_cpu intel-pentium3: the book builds Rust for its i686 target",
                   "a selected package that needs SSE2");
    config.selected_packages = {"blfs:cbindgen"};
    require_throws([&] { (void)resolve(); },
                   "Selected package 'blfs:cbindgen' needs blfs:rust, which builds only for "
                   "processors with sse2",
                   "a package built with Rust");
    config.selected_packages = {"blfs:viewer"};
    const core::BuildPlan viewer = resolve();
    require(viewer.nodes.contains("blfs:viewer") && !viewer.nodes.contains("blfs:cbindgen") &&
                !viewer.nodes.contains("blfs:rust"),
            "a recommended package built with Rust is left out");
    require(has_warning(viewer, "Not scheduling recommended dependency blfs:cbindgen of "
                                "blfs:viewer: it needs blfs:rust, which builds only for "
                                "processors with sse2, not for target_cpu intel-pentium3"),
            "the left-out package is reported with the package that stops it");

    use_target("i686", "");
    config.selected_packages = {"blfs:rust"};
    require_throws([&] { (void)resolve(); },
                   "builds only for processors with sse2, not for target_arch i686 without a "
                   "target_cpu",
                   "an i686 plan without a preset promises no SSE2");

    use_target("i686", "intel-pentium4-northwood");
    config.selected_packages = {"blfs:viewer"};
    const core::BuildPlan northwood = resolve();
    require(northwood.nodes.contains("blfs:cbindgen") && northwood.nodes.contains("blfs:rust"),
            "a processor with SSE2 builds Rust");

    use_target("x86_64", "");
    const core::BuildPlan x86_64 = resolve();
    require(x86_64.nodes.contains("blfs:cbindgen") && x86_64.nodes.contains("blfs:rust"),
            "x86_64 builds Rust");
}
} // namespace

/// @brief Runs the arch rule checks.
/// @param argc Argument count.
/// @param argv Case filters and `--list` (see alfs::test::CaseRunner).
/// @return Zero when every selected case passes, one when a case fails, kSkipExitCode
///         when the filter selects no case.
/// @throws None.
int main(int argc, char **argv)
{
    alfs::test::CaseRunner cases(argc, argv);
    cases.run("target_arch_problem", test_target_arch_problem);
    cases.run("replace_machine_name", test_replace_machine_name);
    cases.run("rejected_rules", test_rejected_rules);
    cases.run("shipped_rules_without_cpu", test_shipped_rules_without_cpu);
    cases.run("shipped_rules_with_cpu", test_shipped_rules_with_cpu);
    cases.run("custom_rules", test_custom_rules);
    cases.run("resolver_only_packages", test_resolver_only_packages);
    cases.run("resolver_targets", test_resolver_targets);
    cases.run("target_features", test_target_features);
    cases.run("feature_rules", test_feature_rules);
    cases.run("shipped_rules_without_sse", test_shipped_rules_without_sse);
    cases.run("shipped_rules_without_sse2", test_shipped_rules_without_sse2);
    cases.run("shipped_rules_with_sse2", test_shipped_rules_with_sse2);
    cases.run("resolver_feature_packages", test_resolver_feature_packages);
    cases.run("shipped_compiler_rules_32bit", test_shipped_compiler_rules_32bit);
    cases.run("shipped_compiler_rules_x86_64", test_shipped_compiler_rules_x86_64);
    return cases.finish();
}
