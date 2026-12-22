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
    return cases.finish();
}
