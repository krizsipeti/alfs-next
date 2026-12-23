#include "alfs/core/BuildPlan.hpp"
#include "alfs/core/CommandCatalog.hpp"
#include "alfs/core/Config.hpp"
#include "alfs/core/KernelOptions.hpp"
#include "alfs/core/PackageNode.hpp"
#include "alfs/parser/BookLoaderFactory.hpp"
#include "alfs/parser/KernelOptionScreen.hpp"
#include "alfs/tui/KernelOptionList.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include <sys/stat.h>

#include "TestSupport.hpp"
#include "TestTempDir.hpp"

namespace
{
namespace fs = std::filesystem;
using alfs::core::KernelOption;
using alfs::core::KernelOptionAction;
using alfs::core::KernelRequirement;
using alfs::core::PackageNode;

using alfs::test::require;

/// @brief Finds an option by symbol.
/// @param options Options.
/// @param symbol Symbol without `CONFIG_`.
/// @return The option.
/// @throws std::runtime_error If it is missing.
const KernelOption &option_of(const std::vector<KernelOption> &options, std::string_view symbol)
{
    const auto found = std::ranges::find(options, symbol, &KernelOption::symbol);
    require(found != options.end(), std::string(symbol) + " is parsed");
    return *found;
}

/// @brief Finds a requirement by symbol.
/// @param requirements Requirements.
/// @param symbol Symbol without `CONFIG_`.
/// @return The requirement.
/// @throws std::runtime_error If it is missing.
const KernelRequirement &requirement_of(const std::vector<KernelRequirement> &requirements,
                                        std::string_view symbol)
{
    const auto found = std::ranges::find(requirements, symbol, &KernelRequirement::symbol);
    require(found != requirements.end(), std::string(symbol) + " is consolidated");
    return *found;
}

/// @brief Writes a file, creating its directory.
/// @param path File.
/// @param text Content.
/// @throws None.
void write_file(const fs::path &path, const std::string &text)
{
    fs::create_directories(path.parent_path());
    std::ofstream(path) << text;
}

/// @brief Reads a whole file.
/// @param path File.
/// @return Content.
/// @throws None.
std::string read_file(const fs::path &path)
{
    const std::ifstream input(path);
    std::ostringstream content;
    content << input.rdbuf();
    return content.str();
}

/// @brief The generated qemu screen, the hand-written form, and the special markers.
/// @throws std::runtime_error If a line is read wrongly.
void test_screen_parsing()
{
    const std::string qemu =
        "[*] Virtualization --->                                [VIRTUALIZATION]\n"
        "  <*/M>   Kernel-based Virtual Machine (KVM) support            [KVM]\n"
        "  # Enable the option for your CPU:\n"
        "  < /*/M> KVM for Intel (and compatible) processors support [KVM_INTEL]\n"
        "  < /*/M> KVM for AMD processors support                      [KVM_AMD]\n"
        "\n"
        "Device Drivers --->\n"
        "  [*] Network device support --->                    [NETDEVICES]\n"
        "    <*/M>   Universal TUN/TAP device driver support            [TUN]\n";
    const std::vector<KernelOption> options = alfs::parser::parse_kernel_option_screen(qemu);
    require(options.size() == 6, "six options in the qemu screen");
    require(option_of(options, "VIRTUALIZATION").allowed == alfs::core::kKernelStateBuiltin,
            "[*] is built in");
    const KernelOption &kvm = option_of(options, "KVM");
    require(kvm.allowed == (alfs::core::kKernelStateBuiltin | alfs::core::kKernelStateModule),
            "<*/M> is y or m");
    require(kvm.menu_path == std::vector<std::string>{"Virtualization"}, "KVM menu path");
    require(kvm.prompt == "Kernel-based Virtual Machine (KVM) support", "KVM prompt");
    const KernelOption &intel = option_of(options, "KVM_INTEL");
    require(intel.allowed == alfs::core::kKernelStateAny, "< /*/M> accepts every state");
    require(intel.comment == "Enable the option for your CPU:", "comment before the option");
    require(intel.depends_on.empty(), "a sibling is not a dependent option");
    require(option_of(options, "KVM_AMD").comment.empty(), "a comment belongs to one option");
    require(option_of(options, "TUN").menu_path ==
                std::vector<std::string>{"Device Drivers", "Network device support"},
            "TUN menu path");

    const std::string mixed =
        "Device Drivers  - - -&gt;\n"
        "  Graphics support --->\n"
        "    <*/M>   Direct Rendering Manager (XFree86 4.1.0 and higher DRI support) --->\n"
        "                                                     ...  [DRM]\n"
        "    < /*/M> AMD GPU                                       [DRM_AMDGPU]\n"
        "    [*]       Enable amdgpu support for SI parts       [DRM_AMDGPU_SI]\n"
        "    < /*/M> ATI Radeon                                    [DRM_RADEON]\n"
        "    <*>     Event interface               [CONFIG_INPUT_EVDEV]\n"
        "    [ ] Disabled thing                              [OLD_THING]\n"
        "    < /M> Only a module or off                       [MOD_OR_OFF]\n"
        "    -*- Forced by others                             [FORCED]\n"
        "    (X) Selected choice entry                        [CHOICE_A]\n"
        "    ( ) Other choice entry                           [CHOICE_B]\n"
        "    (landlock) Ordered list of LSMs                  [LSM]\n"
        "    (*) Force probe                                  [FORCE_PROBE]\n"
        "    -*- Cryptographic API --->\n"
        "    some prose without a marker                      [NOT_AN_OPTION]\n";
    const std::vector<KernelOption> more = alfs::parser::parse_kernel_option_screen(mixed);
    require(option_of(more, "DRM").allowed ==
                (alfs::core::kKernelStateBuiltin | alfs::core::kKernelStateModule),
            "a `...  [DRM]` line completes the line before it");
    require(option_of(more, "DRM_AMDGPU_SI").depends_on == "DRM_AMDGPU",
            "a further indented prompt depends on the optional option above it");
    require(option_of(more, "DRM_RADEON").depends_on.empty(), "the next sibling has no condition");
    require(option_of(more, "INPUT_EVDEV").allowed == alfs::core::kKernelStateBuiltin,
            "[CONFIG_X] symbols lose the prefix");
    require(option_of(more, "OLD_THING").allowed == alfs::core::kKernelStateOff, "[ ] is off");
    require(option_of(more, "MOD_OR_OFF").allowed ==
                (alfs::core::kKernelStateOff | alfs::core::kKernelStateModule),
            "< /M> is off or module");
    require(option_of(more, "FORCED").allowed == alfs::core::kKernelStateBuiltin, "-*- is y");
    require(option_of(more, "CHOICE_A").allowed == alfs::core::kKernelStateBuiltin,
            "(X) selects the choice entry");
    require(std::ranges::find(more, "CHOICE_B", &KernelOption::symbol) == more.end(),
            "an unselected choice entry is left out");
    require(option_of(more, "LSM").allowed == 0 && option_of(more, "LSM").value == "landlock",
            "(value) is a value option");
    require(option_of(more, "FORCE_PROBE").value == "*", "(*) is the value *");
    require(std::ranges::find(more, "NOT_AN_OPTION", &KernelOption::symbol) == more.end(),
            "a line without a marker is not an option");
}

/// @brief Merging, actions, settings, fragments, and listings.
/// @throws std::runtime_error If a requirement is merged wrongly.
void test_consolidation()
{
    using namespace alfs::core;
    PackageNode first{.node_id = "blfs:first"};
    first.kernel_options = {{.symbol = "NET", .allowed = kKernelStateBuiltin},
                            {.symbol = "TUN", .allowed = kKernelStateBuiltin | kKernelStateModule},
                            {.symbol = "KVM_AMD", .allowed = kKernelStateAny},
                            {.symbol = "CHILD",
                             .allowed = kKernelStateBuiltin,
                             .comment = "For radeonsi:",
                             .depends_on = "PARENT"},
                            {.symbol = "CLASH", .allowed = kKernelStateBuiltin},
                            {.symbol = "LSM", .value = "landlock"},
                            {.symbol = "OLD", .allowed = kKernelStateOff}};
    PackageNode second{.node_id = "blfs:second"};
    second.kernel_options = {{.symbol = "NET", .allowed = kKernelStateBuiltin | kKernelStateModule},
                             {.symbol = "TUN", .allowed = kKernelStateAny},
                             {.symbol = "CHILD", .allowed = kKernelStateBuiltin},
                             {.symbol = "CLASH", .allowed = kKernelStateOff},
                             {.symbol = "LSM", .value = "selinux"}};
    const std::vector<KernelRequirement> requirements =
        consolidate_kernel_options(std::vector<const PackageNode *>{&first, &second});
    require(std::ranges::is_sorted(requirements, {}, &KernelRequirement::symbol), "symbol order");
    const KernelRequirement &net = requirement_of(requirements, "NET");
    require(net.action == KernelOptionAction::Enable, "[*] and <*/M> give y");
    require(net.packages == std::vector<std::string>{"blfs:first", "blfs:second"},
            "both packages are named once");
    require(requirement_of(requirements, "TUN").action == KernelOptionAction::EnableOrModule,
            "<*/M> and < /*/M> give y or m");
    require(requirement_of(requirements, "KVM_AMD").action == KernelOptionAction::Optional,
            "< /*/M> alone is optional");
    require(requirement_of(requirements, "CHILD").depends_on.empty(),
            "an unconditional request drops the condition");
    require(requirement_of(requirements, "CHILD").comments ==
                std::vector<std::string>{"For radeonsi:"},
            "comments are kept");
    const KernelRequirement &clash = requirement_of(requirements, "CLASH");
    require(clash.action == KernelOptionAction::Conflict &&
                clash.conflict == "blfs:first wants y, blfs:second wants n",
            "y against n is a conflict");
    require(requirement_of(requirements, "LSM").action == KernelOptionAction::Conflict,
            "different values conflict");
    require(requirement_of(requirements, "OLD").action == KernelOptionAction::Disable,
            "[ ] is off");

    const std::vector<std::string> settings = kernel_option_settings(requirements);
    require(settings == std::vector<std::string>{"CHILD y", "NET y", "OLD n", "TUN ym"},
            "settings leave out optional, value, and conflicting entries");
    PackageNode conditional{.node_id = "blfs:mesa"};
    conditional.kernel_options = {
        {.symbol = "DRM_AMDGPU_SI", .allowed = kKernelStateBuiltin, .depends_on = "DRM_AMDGPU"}};
    const auto mesa = consolidate_kernel_options(std::vector<const PackageNode *>{&conditional});
    require(kernel_option_settings(mesa) == std::vector<std::string>{"DRM_AMDGPU_SI y DRM_AMDGPU"},
            "a condition is the third word");

    const std::string fragment = kernel_config_fragment(requirements);
    for (const std::string expected :
         {"CONFIG_NET=y\n", "CONFIG_TUN=y\n", "# CONFIG_OLD is not set\n",
          "# optional: CONFIG_KVM_AMD (blfs:first)\n", "# conflict: CONFIG_CLASH: "})
    {
        require(fragment.find(expected) != std::string::npos, "fragment has " + expected);
    }
    const std::string listing = format_kernel_requirements(requirements);
    require(listing.starts_with("Built in:\n"), "the listing starts with what the build sets");
    require(listing.find("CONFIG_TUN") < listing.find("Optional:"), "groups are ordered");
    require(format_kernel_requirements({}) == "The planned packages ask for no kernel options.\n",
            "an empty listing says so");

    const std::vector<KernelRequirement> listed = alfs::tui::list_kernel_requirements(
        {first, second, conditional},
        [](const PackageNode &package) { return package.node_id != "blfs:second"; });
    require(requirement_of(listed, "CLASH").action == KernelOptionAction::Enable,
            "only the wanted packages are merged");
    require(listed.front().action == KernelOptionAction::Enable &&
                listed.back().action == KernelOptionAction::Optional,
            "the menu list is ordered by action");
    const std::string row = alfs::tui::kernel_option_row(requirement_of(listed, "DRM_AMDGPU_SI"));
    require(row.find("CONFIG_DRM_AMDGPU_SI  (mesa)  if CONFIG_DRM_AMDGPU") != std::string::npos,
            "row: " + row);
    const std::vector<std::string> details =
        alfs::tui::kernel_option_details(requirement_of(listed, "KVM_AMD"));
    require(details.back().starts_with("Left as configured"), "optional entries are left alone");
}

/// @brief The plan's kernel node gets the settings, and only it changes its hash.
/// @throws std::runtime_error If the plan is updated wrongly.
void test_plan_application()
{
    using namespace alfs::core;
    BuildPlan plan;
    const PackageNode kernel{.node_id = "lfs:ch-bootable-kernel", .xml_id = "ch-bootable-kernel"};
    PackageNode qemu{.node_id = "blfs:qemu", .xml_id = "qemu"};
    qemu.kernel_options = {{.symbol = "KVM", .allowed = kKernelStateBuiltin | kKernelStateModule},
                           {.symbol = "NOPE", .allowed = kKernelStateBuiltin}};
    PackageNode other{.node_id = "blfs:other", .xml_id = "other"};
    other.kernel_options = {{.symbol = "NOPE", .allowed = kKernelStateOff}};
    const std::string kernel_hash = kernel.compute_node_hash();
    const std::string qemu_hash = qemu.compute_node_hash();
    for (const PackageNode &node : {kernel, qemu, other})
    {
        plan.nodes[node.node_id] = node;
        plan.execution_order.push_back(node.node_id);
    }
    require(apply_kernel_package_options(plan) == 1, "one setting applied");
    const PackageNode &planned_kernel = plan.nodes.at("lfs:ch-bootable-kernel");
    require(planned_kernel.kernel_settings == std::vector<std::string>{"KVM ym"}, "KVM setting");
    require(planned_kernel.compute_node_hash() != kernel_hash, "settings change the kernel hash");
    require(plan.nodes.at("blfs:qemu").compute_node_hash() == qemu_hash,
            "book options do not change a package hash");
    require(plan.warnings.size() == 1 &&
                plan.warnings.front().find("CONFIG_NOPE") != std::string::npos,
            "a conflict is a plan warning");
    const nlohmann::json json = plan;
    const BuildPlan loaded = json.get<BuildPlan>();
    require(loaded.nodes.at("blfs:qemu").kernel_options.size() == 2 &&
                loaded.nodes.at("lfs:ch-bootable-kernel").kernel_settings.size() == 1,
            "the plan keeps options and settings");

    BuildPlan without_kernel;
    without_kernel.nodes["blfs:qemu"] = qemu;
    without_kernel.execution_order = {"blfs:qemu"};
    require(apply_kernel_package_options(without_kernel) == 0, "nothing applied without a kernel");
    require(without_kernel.warnings.size() == 1 &&
                without_kernel.warnings.front().find("kernel-options") != std::string::npos,
            "a plan without a kernel points to kernel-options");
}

/// @brief Runs the generated script with bash against a fake `scripts/config` and `make`.
/// @throws std::runtime_error If the states or warnings are wrong.
void test_script()
{
    const alfs::test::TempDir directory("alfs-kernel-options");
    const fs::path &tree = directory.path();
    // State file: one `SYMBOL=state` line per set symbol; missing means undef.
    write_file(tree / ".config", "ALREADY_MODULE=m\nBUILTIN_DRIVER=y\nPARENT_ON=m\n");
    write_file(tree / "scripts" / "config", R"(#!/bin/bash
set -e
file=.config
state() { grep -m1 "^$1=" "$file" | cut -d= -f2 || true; }
set_state() { grep -v "^$1=" "$file" > "$file.new" || true; echo "$1=$2" >> "$file.new"; mv "$file.new" "$file"; }
case "$1" in
  --state) s=$(state "$2"); echo "${s:-undef}" ;;
  --enable) set_state "$2" y ;;
  --module) set_state "$2" m ;;
  --disable) set_state "$2" n ;;
esac
)");
    write_file(tree / "bin" / "make", R"(#!/bin/bash
# olddefconfig drops what the fake kernel lacks.
grep -v '^MISSING=' .config > .config.new || true
mv .config.new .config
)");
    ::chmod((tree / "scripts" / "config").c_str(), 0755);
    ::chmod((tree / "bin" / "make").c_str(), 0755);
    const std::string script = alfs::core::kernel_options_script(
        {"ALREADY_MODULE ym", "NEW_ONE ym", "BUILTIN_DRIVER nm", "OFF_ONE n", "MODULE_ONE m",
         "MISSING y", "UNDER_OFF y PARENT_OFF", "UNDER_ON y PARENT_ON"});
    write_file(tree / "apply.sh", script);
    const std::string command = "cd '" + tree.string() + "' && PATH='" + (tree / "bin").string() +
                                ":/usr/bin:/bin' bash apply.sh 2> warnings.txt";
    // NOLINTNEXTLINE(cert-env33-c,concurrency-mt-unsafe)
    require(std::system(command.c_str()) == 0, "the script runs");
    const std::string config = read_file(tree / ".config");
    for (const std::string expected : {"ALREADY_MODULE=m", "NEW_ONE=y", "BUILTIN_DRIVER=m",
                                       "OFF_ONE=n", "MODULE_ONE=m", "UNDER_ON=y"})
    {
        require(config.find(expected) != std::string::npos, ".config has " + expected);
    }
    require(config.find("UNDER_OFF") == std::string::npos, "a setting under an off option waits");
    require(read_file(tree / "warnings.txt") ==
                "[KERNEL-OPTIONS] CONFIG_MISSING is undef, wanted y\n",
            "only the setting olddefconfig dropped is reported");
    require(alfs::core::kernel_options_script({}).empty(), "no settings, no script");
}

/// @brief The processor family of a 32-bit x86 kernel: symbols, defaults, settings, and the
///        kernel node of a plan.
/// @throws std::runtime_error If a family, a setting, or the kernel node is wrong.
void test_kernel_cpu_family()
{
    using namespace alfs::core;
    require(is_x86_32_kernel_cpu("M586TSC") && is_x86_32_kernel_cpu("MPENTIUMM") &&
                is_x86_32_kernel_cpu("MGEODE_LX") && is_x86_32_kernel_cpu("MATOM"),
            "the families of the 32-bit kernel are known");
    require(!is_x86_32_kernel_cpu("MCORE2") && !is_x86_32_kernel_cpu("M486") &&
                !is_x86_32_kernel_cpu("GENERIC_CPU") && !is_x86_32_kernel_cpu("m686") &&
                !is_x86_32_kernel_cpu(""),
            "families Linux 6.15 removed, 64-bit choices, and other spellings are not");
    require(x86_32_kernel_cpu_needs_i686("M686") && x86_32_kernel_cpu_needs_i686("MK7") &&
                x86_32_kernel_cpu_needs_i686("MPENTIUMM") &&
                !x86_32_kernel_cpu_needs_i686("M586MMX") &&
                !x86_32_kernel_cpu_needs_i686("MGEODE_LX") && !x86_32_kernel_cpu_needs_i686("NOPE"),
            "only the kernels of family 6 processors need an i686");
    require(kernel_cpu_family("i686", "") == "M686" && kernel_cpu_family("i586", "") == "M586TSC" &&
                kernel_cpu_family("i586", "MK6") == "MK6" &&
                kernel_cpu_family("x86_64", "MK7").empty() &&
                kernel_cpu_family("aarch64", "").empty() && kernel_cpu_family("", "").empty(),
            "the preset's family or the architecture's default, for 32-bit x86 only");

    const std::vector<std::string> settings = kernel_cpu_settings("MPENTIUMM");
    require(!settings.empty() && settings.front() == "64BIT n" && settings.back() == "MPENTIUMM y",
            "the 64-bit kernel off first, the family on last");
    require(std::ranges::count(settings, "HIGHMEM4G y") == 1,
            "high memory support on, as the book asks of a 32-bit system");
    require(std::ranges::count(settings, "M686 n") == 1 &&
                std::ranges::count(settings, "MCORE2 n") == 1 &&
                std::ranges::count(settings, "M486 n") == 1 &&
                std::ranges::count(settings, "MPENTIUMM n") == 0,
            "every other family is switched off, the removed ones too");
    require(settings.size() == 27,
            "64BIT, HIGHMEM4G, 16 other families, 8 removed ones, and the family");
    require(std::ranges::all_of(settings, [](const std::string &setting)
                                { return is_kernel_cpu_setting(setting); }),
            "each line is recognized as a processor setting");
    require(!is_kernel_cpu_setting("KVM y") && !is_kernel_cpu_setting("64BITS y") &&
                !is_kernel_cpu_setting("M686X n"),
            "package options are not processor settings");
    require(kernel_cpu_settings("").empty(), "no family, no settings");
    require(kernel_cpu_setting_family(settings) == "MPENTIUMM" &&
                kernel_cpu_setting_family({"KVM y", "M686 n"}).empty(),
            "the family a node's settings turn on is found");

    BuildPlan plan;
    PackageNode kernel{.node_id = "lfs:ch-bootable-kernel", .xml_id = "ch-bootable-kernel"};
    kernel.kernel_settings = {"KVM ym", "M686 y", "HIGHMEM4G n"};
    plan.nodes[kernel.node_id] = kernel;
    plan.execution_order = {kernel.node_id};
    const PackageNode &planned = plan.nodes.at(kernel.node_id);
    const std::string package_hash = planned.compute_node_hash();
    require(apply_kernel_cpu_settings(plan, "") == 0 && planned.kernel_settings.size() == 3,
            "an empty family changes nothing");
    require(apply_kernel_cpu_settings(plan, "M586TSC") == 27, "the family's settings are added");
    std::vector<std::string> expected = {"KVM ym"};
    const std::vector<std::string> family = kernel_cpu_settings("M586TSC");
    expected.insert(expected.end(), family.begin(), family.end());
    require(planned.kernel_settings == expected,
            "a package's processor and high memory settings give way, its other options stay");
    const std::string family_hash = planned.compute_node_hash();
    require(family_hash != package_hash, "the family is part of the kernel's hash");
    static_cast<void>(apply_kernel_cpu_settings(plan, "M586TSC"));
    require(planned.kernel_settings == expected && planned.compute_node_hash() == family_hash,
            "applying the family again changes nothing");
    static_cast<void>(apply_kernel_cpu_settings(plan, "MK6"));
    require(planned.compute_node_hash() != family_hash &&
                kernel_cpu_setting_family(planned.kernel_settings) == "MK6",
            "another family rebuilds the kernel");

    BuildPlan without_kernel;
    without_kernel.nodes["blfs:qemu"] = PackageNode{.node_id = "blfs:qemu", .xml_id = "qemu"};
    without_kernel.execution_order = {"blfs:qemu"};
    require(apply_kernel_cpu_settings(without_kernel, "M686") == 0 &&
                without_kernel.nodes.at("blfs:qemu").kernel_settings.empty() &&
                without_kernel.warnings.empty(),
            "a plan without a kernel gets nothing");
}

/// @brief Runs the processor family settings against a fake kernel whose processor choice,
///        like older kernels, keeps the first member that is on and switches off the others.
/// @throws std::runtime_error If the family does not win or a warning is wrong.
void test_kernel_cpu_script()
{
    const alfs::test::TempDir directory("alfs-kernel-cpu");
    const fs::path &tree = directory.path();
    write_file(tree / "scripts" / "config", R"(#!/bin/bash
set -e
file=.config
state() { grep -m1 "^$1=" "$file" | cut -d= -f2 || true; }
set_state() { grep -v "^$1=" "$file" > "$file.new" || true; echo "$1=$2" >> "$file.new"; mv "$file.new" "$file"; }
case "$1" in
  --state) s=$(state "$2"); echo "${s:-undef}" ;;
  --enable) set_state "$2" y ;;
  --module) set_state "$2" m ;;
  --disable) set_state "$2" n ;;
esac
)");
    // Every symbol of this fake kernel that starts with M is a processor family.
    write_file(tree / "bin" / "make", R"(#!/bin/bash
kept=
while IFS= read -r line; do
  case "$line" in
    M*=y) if [ -z "$kept" ]; then kept=$line; echo "$line"; else echo "${line%=y}=n"; fi ;;
    *) echo "$line" ;;
  esac
done < .config > .config.new
mv .config.new .config
)");
    ::chmod((tree / "scripts" / "config").c_str(), 0755);
    ::chmod((tree / "bin" / "make").c_str(), 0755);
    const auto apply = [&tree](const std::vector<std::string> &settings)
    {
        // A 64-bit configuration of a kernel that still has the K8 family.
        write_file(tree / ".config", "64BIT=y\nM686=y\nMK8=y\n");
        write_file(tree / "apply.sh", alfs::core::kernel_options_script(settings));
        const std::string command = "cd '" + tree.string() + "' && PATH='" +
                                    (tree / "bin").string() +
                                    ":/usr/bin:/bin' bash apply.sh 2> warnings.txt";
        // NOLINTNEXTLINE(cert-env33-c,concurrency-mt-unsafe)
        require(std::system(command.c_str()) == 0, "the script runs");
    };
    apply(alfs::core::kernel_cpu_settings("M586TSC"));
    const std::string config = read_file(tree / ".config");
    for (const std::string expected : {"64BIT=n", "HIGHMEM4G=y", "M686=n", "MK8=n", "M586TSC=y"})
    {
        require(config.find(expected) != std::string::npos, ".config has " + expected);
    }
    require(read_file(tree / "warnings.txt").empty(), "every processor setting holds");
    // Turning on the family alone would leave an earlier member on, which wins.
    apply({"M586TSC y"});
    require(read_file(tree / "warnings.txt") == "[KERNEL-OPTIONS] CONFIG_M586TSC is n, wanted y\n",
            "without the other families off, the choice keeps M686");
}

/// @brief Loads a fixture BLFS book with an included kernel screen and a reference.
/// @throws std::runtime_error If the loaded options are wrong.
void test_book_loading()
{
    const alfs::test::TempDir directory("alfs-kernel-book");
    const fs::path &root = directory.path();
    write_file(root / "general.ent", "<!ENTITY downloads \"https://downloads.test\">\n");
    write_file(root / "index.xml", R"(<book xmlns:xi="http://www.w3.org/2001/XInclude">
  <xi:include href="net/net.xml"/>
</book>)");
    write_file(root / "net" / "net.xml",
               R"(<part xmlns:xi="http://www.w3.org/2001/XInclude"><title>Networking</title>
  <chapter><title>Programs</title>
  <xi:include href="wireless-kernel.xml"/>
  <xi:include href="vmtool.xml"/>
  <xi:include href="wifitool.xml"/>
  </chapter>
</part>)");
    write_file(root / "net" / "wireless-kernel-kernel.xml",
               "<?xml version=\"1.0\"?>\n<!DOCTYPE note PUBLIC \"x\" \"y\">\n"
               "<screen>[*] Networking support ---&gt;                    [NET]\n"
               "  [*] Wireless ---&gt;                             [WIRELESS]\n"
               "    &lt;*/M&gt; cfg80211 - wireless configuration API     [CFG80211]</screen>\n");
    write_file(root / "net" / "wireless-kernel.xml",
               R"(<sect1 id="wireless-kernel" xmlns:xi="http://www.w3.org/2001/XInclude">
  <title>Configuring the Linux Kernel for Wireless</title>
  <xi:include href="wireless-kernel-kernel.xml"/>
</sect1>)");
    write_file(root / "net" / "vmtool-kernel.xml",
               "<screen>[*] Virtualization ---&gt;  [VIRTUALIZATION]\n"
               "  &lt;*/M&gt; Kernel-based <emphasis role='blue'>V</emphasis>irtual Machine  "
               "[KVM]</screen>\n");
    const std::string package = R"(<sect2 role="package"><itemizedlist><listitem><para>Download:
  <ulink url="https://downloads.test/NAME-1.0.tar.xz"/></para></listitem></itemizedlist></sect2>
  <sect2 role="installation"><title>Installation</title>
  <screen><userinput>make</userinput></screen></sect2>)";
    std::string vmtool = R"(<sect1 id="vmtool" xmlns:xi="http://www.w3.org/2001/XInclude">
  <title>vmtool-1.0</title>)" +
                         package +
                         R"(
  <sect2 role="kernel" id="vmtool-kernel"><title>Kernel Configuration</title>
    <xi:include href="vmtool-kernel.xml"/>
    <screen revision="sysv">[*] Only for SysV  [SYSV_ONLY]</screen>
  </sect2>
</sect1>)";
    vmtool.replace(vmtool.find("NAME"), 4, "vmtool");
    write_file(root / "net" / "vmtool.xml", vmtool);
    std::string wifitool = R"(<sect1 id="wifitool"><title>wifitool-1.0</title>)" + package +
                           R"(
  <sect2 role="kernel"><title>Kernel Configuration</title>
    <para>Read <xref linkend="wireless-kernel"/>; see also <xref linkend="vmtool"/>.</para>
  </sect2>
</sect1>)";
    wifitool.replace(wifitool.find("NAME"), 4, "wifitool");
    write_file(root / "net" / "wifitool.xml", wifitool);

    const auto loader = alfs::parser::make_book_loader(alfs::core::BookSource::BLFS, "systemd");
    const std::vector<PackageNode> nodes = loader->load_book_directory(root);
    const auto node_of = [&nodes](const std::string &id) -> const PackageNode &
    {
        const auto found = std::ranges::find(nodes, id, &PackageNode::node_id);
        require(found != nodes.end(), id + " is loaded");
        return *found;
    };
    const PackageNode &vm = node_of("blfs:vmtool");
    require(vm.kernel_options.size() == 2, "the included screen is read, the SysV one is not");
    require(option_of(vm.kernel_options, "KVM").prompt == "Kernel-based Virtual Machine",
            "emphasis inside the prompt is kept as text");
    require(vm.steps.size() == 1, "the kernel screen adds no command");
    const PackageNode &wifi = node_of("blfs:wifitool");
    require(wifi.kernel_options.size() == 3, "the referenced page's options are copied");
    require(option_of(wifi.kernel_options, "CFG80211").via == "wireless-kernel",
            "a copied option names where it came from");
    require(wifi.kernel_option_refs.empty(), "references are resolved");
}

/// @brief `[system].kernel_package_options` and the `kernel-options` command.
/// @throws std::runtime_error If the setting or the command misbehaves.
void test_config_and_command()
{
    const alfs::test::TempDir directory("alfs-kernel-command");
    const fs::path config_path = directory.path() / "distro.toml";
    write_file(config_path, "[system]\nkernel_package_options = true\n");
    alfs::core::DistroConfig config =
        alfs::core::DistroConfig::load_from_file(config_path.string());
    require(config.kernel_package_options, "the setting is read");
    require(config.load_warnings.empty(), "the key is known");
    require(config.to_toml().find("kernel_package_options = true") != std::string::npos,
            "an enabled setting is written");
    config.kernel_package_options = false;
    require(config.to_toml().find("kernel_package_options") == std::string::npos,
            "the default is not written");
    require(alfs::core::find_command_spec("kernel-options") != nullptr, "the command is listed");

    alfs::core::BuildPlan plan;
    PackageNode kernel{.node_id = "lfs:ch-bootable-kernel", .xml_id = "ch-bootable-kernel"};
    PackageNode qemu{.node_id = "blfs:qemu", .xml_id = "qemu"};
    qemu.kernel_options = {{.symbol = "KVM", .allowed = alfs::core::kKernelStateBuiltin}};
    plan.nodes = {{kernel.node_id, kernel}, {qemu.node_id, qemu}};
    plan.execution_order = {kernel.node_id, qemu.node_id};
    alfs::core::apply_kernel_package_options(plan);
    alfs::core::save_build_plan(plan, directory.path() / "plan");
    const std::string command = "cd '" + directory.path().string() +
                                "' && '" ALFS_BUILDER_PATH
                                "' --events events.jsonl kernel-options --plan plan "
                                "--fragment kernel.fragment > out.txt 2>&1";
    // NOLINTNEXTLINE(cert-env33-c,concurrency-mt-unsafe)
    require(std::system(command.c_str()) == 0, "kernel-options succeeds");
    const std::string output = read_file(directory.path() / "out.txt");
    require(output.find("CONFIG_KVM") != std::string::npos &&
                output.find("(blfs:qemu)") != std::string::npos,
            "the listing names the option and the package");
    require(output.find("Kernel build: 1 applied by the kernel build") != std::string::npos,
            "the listing says the kernel applies it");
    require(read_file(directory.path() / "kernel.fragment").find("CONFIG_KVM=y\n") !=
                std::string::npos,
            "the fragment is written");
    bool summary = false;
    std::ifstream events(directory.path() / "events.jsonl");
    for (std::string line; std::getline(events, line);)
    {
        const nlohmann::json event = nlohmann::json::parse(line);
        summary = summary || event.value("event", "") == "summary";
    }
    require(summary, "a summary event is written");

    // A 32-bit plan's processor family is listed apart from the packages' options.
    alfs::core::apply_kernel_cpu_settings(plan, "MPENTIUMM");
    alfs::core::save_build_plan(plan, directory.path() / "plan32");
    const std::string command32 = "cd '" + directory.path().string() +
                                  "' && '" ALFS_BUILDER_PATH
                                  "' kernel-options --plan plan32 > out32.txt 2>&1";
    // NOLINTNEXTLINE(cert-env33-c,concurrency-mt-unsafe)
    require(std::system(command32.c_str()) == 0, "kernel-options succeeds on a 32-bit plan");
    const std::string output32 = read_file(directory.path() / "out32.txt");
    require(output32.find("Kernel build: 1 applied by the kernel build") != std::string::npos,
            "the processor settings are not counted as package options: " + output32);
    require(output32.find("Kernel processor family: CONFIG_MPENTIUMM") != std::string::npos,
            "the processor family is named: " + output32);
    require(output32.find("CONFIG_HIGHMEM4G on") != std::string::npos,
            "the 32-bit kernel's high memory support is named: " + output32);
}
} // namespace

/// @brief Runs the kernel option tests.
///
/// @param argc Argument count.
/// @param argv Case filters and `--list` (see alfs::test::CaseRunner).
/// @return Zero when every selected case passes, one when a case fails, kSkipExitCode
///         when the filter selects no case.
int main(int argc, char **argv)
{
    alfs::test::CaseRunner cases(argc, argv);
    cases.run("screen_parsing", test_screen_parsing);
    cases.run("consolidation", test_consolidation);
    cases.run("plan_application", test_plan_application);
    cases.run("script", test_script);
    cases.run("kernel_cpu_family", test_kernel_cpu_family);
    cases.run("kernel_cpu_script", test_kernel_cpu_script);
    cases.run("book_loading", test_book_loading);
    cases.run("config_and_command", test_config_and_command);
    return cases.finish();
}
