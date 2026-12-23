#include "alfs/core/BuildPlan.hpp"
#include "alfs/core/BuildStep.hpp"
#include "alfs/core/ExecContext.hpp"
#include "alfs/core/PackageNode.hpp"
#include "alfs/core/Subprocess.hpp"
#include "alfs/runner/Executor.hpp"
#include "alfs/runner/NamespaceJail.hpp"
#include "alfs/runner/OwnershipMap.hpp"

#include <algorithm>
#include <charconv>
#include <cstddef>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <fstream>
#include <initializer_list>
#include <iostream>
#include <iterator>
#include <map>
#include <optional>
#include <ranges>
#include <span>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include <sys/personality.h>
#include <sys/utsname.h>

#include "TestBuildPlan.hpp"
#include "TestElfFile.hpp"
#include "TestSupport.hpp"
#include "TestTempDir.hpp"
#include "test_chroot_environment.hpp"

namespace
{
namespace fs = std::filesystem;
using alfs::core::ExecContext;
using alfs::runner::NamespaceJail;
using alfs::runner::OwnershipRecording;
using alfs::runner::TargetAbi;
using alfs::test::make_host_package;
using alfs::test::make_plan;
using alfs::test::read_text;
using alfs::test::require;
using alfs::test::run_plan_with_options;

/// @brief Where the chroot sees the ownership recorder (`/usr/lib` exists in the fixtures).
constexpr std::string_view kRecorderDestination = "/usr/lib/.alfs-chown-shim.so";
/// @brief Where the chroot sees the machine name shim (`/usr/lib` exists in the fixtures).
constexpr std::string_view kMachineShimDestination = "/usr/lib/.alfs-uname-shim.so";
/// @brief Execution domain (personality_domain()) of a process running with `PER_LINUX32`.
constexpr std::string_view kLinux32Personality = "00000008";
/// @brief Execution domain (personality_domain()) of a process running with `PER_LINUX`.
constexpr std::string_view kNativePersonality = "00000000";
/// @brief The argument that runs the checks which start real Bubblewrap sandboxes.
constexpr std::string_view kRealSandboxOption = "--real-sandbox";

/// @brief Reduces a `/proc/self/personality` value to its execution domain (`PER_MASK`).
///
/// @details The flags above the domain are inherited, and the checks are about the domain
/// alfs-next sets: under a debugger, or when ThreadSanitizer restarts a program that links
/// its runtime (this test, and the bundled Bubblewrap of a TSan build) with
/// `ADDR_NO_RANDOMIZE`, a step sees `00040000` or `00040008`.
///
/// @param text A line of output.
/// @return The domain as eight hexadecimal digits, such as `00000008`, when @p text is a
///         personality (eight hexadecimal digits); otherwise @p text unchanged.
/// @throws std::bad_alloc If the result cannot be allocated.
std::string personality_domain(std::string_view text)
{
    unsigned long value = 0;
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value, 16);
    if (text.size() != 8 || error != std::errc{} || end != text.data() + text.size())
        return std::string(text);
    return std::format("{:08x}", value & PER_MASK);
}

/// @brief Reduces every personality line of a step's output to its execution domain.
/// @param output Output of commands such as `uname -m; cat /proc/self/personality`.
/// @return The output with personality_domain() applied to each line.
/// @throws std::bad_alloc If the result cannot be allocated.
std::string with_personality_domains(const std::string &output)
{
    std::istringstream lines(output);
    std::string result;
    for (std::string line; std::getline(lines, line);)
        result += personality_domain(line) + "\n";
    return result;
}

/// @brief Returns the machine name of this host, as `uname -m` prints it.
/// @return Machine name, or an empty string when uname fails.
/// @throws None.
std::string host_machine()
{
    struct utsname name{};
    return ::uname(&name) == 0 ? std::string(name.machine) : std::string();
}

/// @brief Writes a file, creating its directory.
/// @param path File to write.
/// @param text Content.
/// @throws std::runtime_error If the file cannot be written.
void write_text(const fs::path &path, std::string_view text)
{
    fs::create_directories(path.parent_path());
    std::ofstream file(path, std::ios::binary | std::ios::trunc);
    file << text;
    file.close();
    if (!file)
        throw std::runtime_error("cannot write " + path.string());
}

/// @brief Reads the lines of a file.
/// @param path File to read.
/// @return Its lines without line breaks; none when it cannot be read.
/// @throws None.
std::vector<std::string> read_lines(const fs::path &path)
{
    std::vector<std::string> lines;
    std::ifstream input(path);
    for (std::string line; std::getline(input, line);)
        lines.push_back(line);
    return lines;
}

/// @brief Tells whether an argument vector holds a sequence of arguments in a row.
/// @param args Bubblewrap arguments.
/// @param sequence Arguments that must follow each other, such as a flag and its values.
/// @return True when @p sequence occurs in @p args.
/// @throws None.
bool has_sequence(const std::vector<std::string> &args,
                  std::initializer_list<std::string_view> sequence)
{
    if (sequence.size() == 0 || args.size() < sequence.size())
        return false;
    for (std::size_t index = 0; index + sequence.size() <= args.size(); ++index)
    {
        if (std::equal(sequence.begin(), sequence.end(),
                       args.begin() + static_cast<std::ptrdiff_t>(index)))
            return true;
    }
    return false;
}

/// @brief Tells whether any argument equals a text.
/// @param args Bubblewrap arguments.
/// @param text Argument to look for.
/// @return True when @p text is one of @p args.
/// @throws None.
bool mentions(const std::vector<std::string> &args, std::string_view text)
{
    return std::ranges::find(args, text) != args.end();
}

/// @brief Returns the value Bubblewrap would give an environment variable.
/// @param args Bubblewrap arguments.
/// @param name Variable name.
/// @return The value after `--setenv <name>`, or no value when it is not set.
/// @throws None.
std::optional<std::string> environment_value(const std::vector<std::string> &args,
                                             std::string_view name)
{
    for (std::size_t index = 0; index + 2 < args.size(); ++index)
    {
        if (args[index] == "--setenv" && args[index + 1] == name)
            return args[index + 2];
    }
    return std::nullopt;
}

/// @brief What a fake Bubblewrap saw: its arguments, and the machine name and the
///        personality it ran with.
struct SandboxRun
{
    /// @brief Arguments alfs-next passed to Bubblewrap.
    std::vector<std::string> args;
    /// @brief `uname -m` as the launched program saw it.
    std::string machine;
    /// @brief Execution domain (personality_domain()) of the launched program.
    std::string personality;
};

/// @brief A fake Bubblewrap (`ALFS_BWRAP`) that records its arguments, `uname -m`, and its
///        personality next to itself instead of starting a sandbox.
class FakeBubblewrap
{
public:
    /// @brief Writes the fake program and points the sandbox at it.
    /// @param directory Directory for the program and its records.
    /// @throws std::runtime_error If the program cannot be written.
    explicit FakeBubblewrap(const fs::path &directory)
        : program_(directory / "bwrap")
    {
        // printf is a builtin; uname and cat run as programs, so they show what the
        // sandbox's programs would see.
        write_text(program_, "#!/bin/sh\nprintf '%s\\n' \"$@\" > \"$0.args\"\n"
                             "uname -m > \"$0.machine\"\n"
                             "cat /proc/self/personality > \"$0.personality\"\n");
        fs::permissions(program_, fs::perms::owner_all);
        ::setenv("ALFS_BWRAP", program_.c_str(), 1);
    }

    FakeBubblewrap(const FakeBubblewrap &) = delete;
    FakeBubblewrap &operator=(const FakeBubblewrap &) = delete;
    FakeBubblewrap(FakeBubblewrap &&) = delete;
    FakeBubblewrap &operator=(FakeBubblewrap &&) = delete;

    /// @brief Stops pointing the sandbox at the fake program.
    /// @throws None.
    ~FakeBubblewrap() { ::unsetenv("ALFS_BWRAP"); }

    /// @brief Runs `true` in a context through the fake program.
    /// @param jail Sandbox under test.
    /// @param context Execution context.
    /// @param env Environment of the commands.
    /// @return What the fake program saw.
    /// @throws std::runtime_error If the run fails.
    [[nodiscard]] SandboxRun run(const NamespaceJail &jail, ExecContext context,
                                 const std::map<std::string, std::string> &env = {}) const
    {
        for (const std::string_view suffix : {".args", ".machine", ".personality"})
            fs::remove(program_.string() + std::string(suffix));
        require(jail.run_in_context(context, "true", env, {}) == 0, "the fake bwrap runs");
        const std::vector<std::string> machine = read_lines(program_.string() + ".machine");
        const std::vector<std::string> personality = read_lines(program_.string() + ".personality");
        return {.args = read_lines(program_.string() + ".args"),
                .machine = machine.empty() ? "" : machine.front(),
                .personality = personality.empty() ? "" : personality_domain(personality.front())};
    }

private:
    /// @brief The fake Bubblewrap.
    fs::path program_;
};

/// @brief Checks which architectures run as 32-bit x86 programs and what a jail keeps of
///        the plan's architecture.
/// @param rootfs Rootfs of the jail.
/// @throws std::runtime_error If a check fails.
void check_target_abi(const fs::path &rootfs)
{
    for (const std::string_view arch : {"i386", "i486", "i586", "i686"})
        require(alfs::runner::target_abi_for_arch(arch) == TargetAbi::Ia32,
                std::string(arch) + " runs as 32-bit x86 programs");
    for (const std::string_view arch : {"x86_64", "aarch64", "riscv64", "", "I686", "i786"})
        require(alfs::runner::target_abi_for_arch(arch) == TargetAbi::Native,
                "'" + std::string(arch) + "' runs natively");

    NamespaceJail jail(rootfs);
    require(jail.target_abi() == TargetAbi::Native && jail.machine_name().empty(),
            "a jail starts native");
    jail.set_target_arch("i686");
    require(jail.target_abi() == TargetAbi::Ia32 && jail.machine_name().empty(),
            "an i686 plan needs no machine name besides the personality's");
    jail.set_target_arch("i586");
    require(jail.target_abi() == TargetAbi::Ia32 && jail.machine_name() == "i586",
            "an i586 plan renames the machine");
    jail.set_target_arch("x86_64");
    require(jail.target_abi() == TargetAbi::Native && jail.machine_name().empty(),
            "another plan resets the jail");
}

/// @brief Checks the personality and the preload libraries of each context with a fake
///        Bubblewrap and fake 32-bit libraries (`ALFS_CHOWN_SHIM32`, `ALFS_UNAME_SHIM32`).
/// @param root Test directory.
/// @param recorder Fake 32-bit ownership recorder.
/// @param machine_shim Fake 32-bit machine name shim.
/// @throws std::runtime_error If a check fails.
void check_fake_sandbox(const fs::path &root, const fs::path &recorder,
                        const fs::path &machine_shim)
{
    // A shell and a dynamic loader: the jail preloads libraries only into such a chroot.
    const fs::path rootfs = root / "rootfs";
    write_text(rootfs / "bin/sh", "");
    write_text(rootfs / "lib/ld-linux.so.2", "");
    fs::create_directories(rootfs / "usr/lib");
    fs::create_directories(rootfs / "sources");
    const FakeBubblewrap bwrap(root / "bin");
    NamespaceJail jail(rootfs, OwnershipRecording::Rootfs);
    const std::string machine = host_machine();

    const SandboxRun native_cross = bwrap.run(jail, ExecContext::HostCrossUser);
    const SandboxRun native_root = bwrap.run(jail, ExecContext::ChrootRoot);
    require(native_root.machine == machine && native_root.personality == kNativePersonality &&
                !mentions(native_root.args, recorder.string()),
            "a native plan's chroot steps run natively with the native recorder");

    jail.set_target_arch("i686");
    for (const ExecContext context : {ExecContext::ChrootRoot, ExecContext::ChrootUnprivileged})
    {
        const SandboxRun run = bwrap.run(jail, context);
        require(run.machine == "i686" && run.personality == kLinux32Personality,
                "the chroot steps of an i686 plan run with PER_LINUX32: " + run.machine + " " +
                    run.personality);
        require(has_sequence(run.args, {"--unshare-all", "--unshare-user", "--disable-userns"}),
                "a 32-bit plan keeps the staged sandbox flags");
        require(!mentions(run.args, machine_shim.string()) &&
                    !environment_value(run.args, "ALFS_UNAME_MACHINE"),
                "PER_LINUX32 already says i686: no machine name shim");
    }
    const SandboxRun root_run = bwrap.run(jail, ExecContext::ChrootRoot);
    require(has_sequence(root_run.args, {"--ro-bind", recorder.string(), kRecorderDestination}) &&
                environment_value(root_run.args, "LD_PRELOAD") == kRecorderDestination &&
                environment_value(root_run.args, "ALFS_OWNERSHIP_LOG") ==
                    "/run/.alfs-ownership.tsv",
            "ChrootRoot of a 32-bit plan preloads the 32-bit recorder");
    const SandboxRun unprivileged = bwrap.run(jail, ExecContext::ChrootUnprivileged);
    require(!mentions(unprivileged.args, recorder.string()) &&
                !environment_value(unprivileged.args, "LD_PRELOAD"),
            "ChrootUnprivileged records no owners");
    const SandboxRun cross = bwrap.run(jail, ExecContext::HostCrossUser);
    require(cross.machine == machine && cross.personality == kNativePersonality,
            "HostCrossUser steps of a 32-bit plan stay native programs");
    require(cross.args == native_cross.args,
            "HostCrossUser steps get the same sandbox for every architecture");

    jail.set_target_arch("i586");
    const SandboxRun i586_root =
        bwrap.run(jail, ExecContext::ChrootRoot, {{"LD_PRELOAD", "/usr/lib/libextra.so"}});
    require(i586_root.personality == kLinux32Personality,
            "the chroot steps of an i586 plan run with PER_LINUX32");
    require(has_sequence(i586_root.args, {"--ro-bind", recorder.string(), kRecorderDestination}) &&
                has_sequence(i586_root.args,
                             {"--ro-bind", machine_shim.string(), kMachineShimDestination}),
            "ChrootRoot of an i586 plan binds the recorder and the machine name shim");
    require(environment_value(i586_root.args, "LD_PRELOAD") ==
                std::string(kRecorderDestination) + ":" + std::string(kMachineShimDestination) +
                    ":/usr/lib/libextra.so",
            "the recorder and the shim come before the commands' own preloads");
    require(environment_value(i586_root.args, "ALFS_UNAME_MACHINE") == "i586",
            "the shim learns the machine name");
    const SandboxRun i586_unprivileged = bwrap.run(jail, ExecContext::ChrootUnprivileged);
    require(!mentions(i586_unprivileged.args, recorder.string()) &&
                has_sequence(i586_unprivileged.args,
                             {"--ro-bind", machine_shim.string(), kMachineShimDestination}) &&
                environment_value(i586_unprivileged.args, "LD_PRELOAD") ==
                    kMachineShimDestination &&
                environment_value(i586_unprivileged.args, "ALFS_UNAME_MACHINE") == "i586",
            "ChrootUnprivileged of an i586 plan preloads only the machine name shim");
    const SandboxRun i586_cross = bwrap.run(jail, ExecContext::HostCrossUser);
    require(i586_cross.args == native_cross.args && i586_cross.personality == kNativePersonality,
            "HostCrossUser steps of an i586 plan are unchanged");
    require(!fs::exists(rootfs / "usr/lib/.alfs-chown-shim.so") &&
                !fs::exists(rootfs / "usr/lib/.alfs-uname-shim.so"),
            "the mount points created for a run are removed after it");

    // Without a /usr/lib directory the shim goes to the chroot's /tmp tmpfs.
    fs::remove_all(rootfs / "usr");
    const SandboxRun fallback = bwrap.run(jail, ExecContext::ChrootUnprivileged);
    require(has_sequence(fallback.args,
                         {"--ro-bind", machine_shim.string(), "/tmp/.alfs-uname-shim.so"}),
            "without /usr/lib the machine name shim is bound in /tmp");

    jail.set_target_arch("x86_64");
    const SandboxRun again = bwrap.run(jail, ExecContext::ChrootUnprivileged);
    require(again.personality == kNativePersonality && !mentions(again.args, machine_shim.string()),
            "a native plan after a 32-bit one runs natively again");
}

/// @brief Checks that a link a build step put in place of `/usr` gets no mount point made
///        behind it: an i586 plan's recorder and machine name shim go to the chroot's `/tmp`.
/// @param root Test directory.
/// @param recorder Fake 32-bit ownership recorder.
/// @param machine_shim Fake 32-bit machine name shim.
/// @throws std::runtime_error If a check fails.
void check_preload_behind_usr_link(const fs::path &root, const fs::path &recorder,
                                   const fs::path &machine_shim)
{
    const fs::path rootfs = root / "rootfs";
    const fs::path host = root / "host";
    // A shell and a dynamic loader: the jail preloads libraries only into such a chroot.
    write_text(rootfs / "bin/sh", "");
    write_text(rootfs / "lib/ld-linux.so.2", "");
    fs::create_directories(host / "lib");
    fs::create_directory_symlink(host, rootfs / "usr");
    const FakeBubblewrap bwrap(root / "bin");
    NamespaceJail jail(rootfs, OwnershipRecording::Rootfs);
    jail.set_target_arch("i586");
    const SandboxRun run = bwrap.run(jail, ExecContext::ChrootRoot);
    require(has_sequence(run.args, {"--ro-bind", recorder.string(), "/tmp/.alfs-chown-shim.so"}) &&
                has_sequence(run.args,
                             {"--ro-bind", machine_shim.string(), "/tmp/.alfs-uname-shim.so"}),
            "with a link in place of /usr both libraries are bound in the chroot's /tmp");
    require(fs::is_empty(host / "lib"), "no mount point stays in the host directory behind /usr");
}

/// @brief Checks the executor's refusals of a 32-bit plan that need no sandbox.
/// @param root Test directory.
/// @throws std::runtime_error If a check fails.
void check_executor_options(const fs::path &root)
{
    alfs::core::BuildPlan plan = make_plan(make_host_package("test:host"));
    plan.target_arch = "i686";
    alfs::runner::BuildOptions live;
    live.target_mode = alfs::runner::TargetMode::Live;
    live.rootfs_dir = "/";
    live.log_dir = root / "live-logs";
    live.dry_run = true;
    std::string refusal;
    try
    {
        alfs::runner::Executor executor(live);
        static_cast<void>(executor.execute_plan(plan));
    }
    catch (const std::runtime_error &error)
    {
        refusal = error.what();
    }
    require(refusal.find("Live mode installs into the running x86_64 system") !=
                    std::string::npos &&
                refusal.find("target_arch i686") != std::string::npos,
            "live mode refuses a 32-bit plan, even in a dry run: " + refusal);
    require(!fs::exists(root / "live-logs"), "a refused live run writes nothing");
}

/// @brief Runs a script in a sandbox and returns its output.
/// @param jail Sandbox.
/// @param context Execution context.
/// @param script Commands.
/// @param log Log file receiving the output.
/// @return The commands' combined output.
/// @throws std::runtime_error If the commands fail.
std::string run_captured(const NamespaceJail &jail, ExecContext context, const std::string &script,
                         const fs::path &log)
{
    fs::remove(log);
    // ThreadSanitizer's _exit() in the forked sandbox launcher writes out the stdio buffers
    // the launcher inherited, so this process's pending output would land in the log.
    std::cout.flush();
    const int status = jail.run_in_context(context, script, {}, {}, "", log, false);
    const std::string output = read_text(log);
    require(status == 0, "the sandbox runs '" + script + "': " + output);
    return output;
}

/// @brief Runs the chroot steps of an i686 plan in a real sandbox: the personality's machine
///        name for chroot steps, the host's for host steps.
/// @param root Test directory.
/// @throws std::runtime_error If a check fails.
void check_real_personality(const fs::path &root)
{
    const fs::path rootfs = root / "personality";
    test_helpers::prepare_chroot_bash(rootfs);
    test_helpers::copy_host_program(rootfs, "uname");
    test_helpers::copy_host_program(rootfs, "cat");
    NamespaceJail jail(rootfs);
    jail.set_target_arch("i686");
    const std::string script = "uname -m; cat /proc/self/personality";
    for (const ExecContext context : {ExecContext::ChrootRoot, ExecContext::ChrootUnprivileged})
    {
        const std::string output = run_captured(jail, context, script, root / "personality.log");
        require(with_personality_domains(output) ==
                    "i686\n" + std::string(kLinux32Personality) + "\n",
                "a chroot step of an i686 plan sees the machine i686: " + output);
    }
    const std::string cross =
        run_captured(jail, ExecContext::HostCrossUser, script, root / "personality.log");
    require(with_personality_domains(cross) ==
                host_machine() + "\n" + std::string(kNativePersonality) + "\n",
            "a host step of an i686 plan sees the host: " + cross);
}

/// @brief Builds an i686 plan with a chroot package through the executor, or checks that
///        the executor refuses it when this alfs-next has no 32-bit ownership recorder.
/// @param root Test directory.
/// @return True when the 32-bit preload libraries exist and the plan was built.
/// @throws std::runtime_error If a check fails.
bool check_executor_plan(const fs::path &root)
{
    const fs::path build_root = root / "executor";
    const fs::path rootfs = build_root / "rootfs";
    test_helpers::prepare_chroot_bash(rootfs);
    test_helpers::copy_host_program(rootfs, "uname");
    auto node = make_host_package("test:machine");
    node.context = ExecContext::ChrootUnprivileged;
    node.steps.push_back(
        {alfs::core::CommandRole::Build, {"uname -m > /sources/machine.txt"}, false});
    alfs::core::BuildPlan plan = make_plan(node);
    plan.target_arch = "i686";
    const alfs::runner::BuildOptions options{};
    if (alfs::runner::ownership_recorder_path(TargetAbi::Ia32).empty())
    {
        std::string refusal;
        try
        {
            static_cast<void>(run_plan_with_options(build_root, plan, options));
        }
        catch (const std::runtime_error &error)
        {
            refusal = error.what();
        }
        require(refusal.find("has no 32-bit ownership recorder (lib32/libalfs_chown_shim.so)") !=
                        std::string::npos &&
                    refusal.find("gcc-multilib") != std::string::npos,
                "without the 32-bit recorder an i686 plan is refused: " + refusal);
        require(!fs::exists(build_root / "logs"), "a refused plan writes no logs");
        return false;
    }
    require(run_plan_with_options(build_root, plan, options), "the i686 plan builds");
    require(read_text(rootfs / "sources/machine.txt") == "i686\n",
            "the executor runs the chroot steps of an i686 plan as 32-bit programs");
    return true;
}

/// @brief Compiles a dynamically linked 32-bit x86 program that prints `uname -m` or calls
///        chown, for the 32-bit preload libraries to work in.
/// @param directory Directory for the source and the program.
/// @return The program, or an empty path when the C compiler cannot link 32-bit programs.
/// @throws std::runtime_error If the source cannot be written.
fs::path compile_x86_32_helper(const fs::path &directory)
{
    const fs::path source = directory / "x86-32-helper.c";
    fs::path program = directory / "x86-32-helper";
    // Strict C17 declares no POSIX names (uid_t) without the feature macro.
    write_text(source, R"c(#define _POSIX_C_SOURCE 200809L
#include <stdio.h>
#include <string.h>
#include <sys/types.h>
#include <sys/utsname.h>
#include <unistd.h>

static unsigned int number(const char *text)
{
    unsigned int value = 0;
    for (; *text >= '0' && *text <= '9'; ++text)
        value = value * 10u + (unsigned int)(*text - '0');
    return value;
}

int main(int argc, char **argv)
{
    struct utsname name;
    if (argc == 2 && strcmp(argv[1], "uname") == 0)
        return uname(&name) == 0 && puts(name.machine) >= 0 ? 0 : 2;
    if (argc == 5 && strcmp(argv[1], "chown") == 0)
        return chown(argv[2], (uid_t)number(argv[3]), (gid_t)number(argv[4])) == 0 ? 0 : 3;
    return 1;
}
)c");
    const alfs::core::SubprocessResult compiled = alfs::core::run_subprocess(
        {.argv = {"cc", "-m32", "-std=c17", "-Wall", "-Wextra", "-Wpedantic", "-o",
                  program.string(), source.string()}});
    if (compiled.exit_code != 0)
    {
        std::cout << compiled.start_error << compiled.output;
        return {};
    }
    return program;
}

/// @brief Runs the 32-bit helper on the host with environment entries.
/// @param helper The helper.
/// @param arguments Its arguments.
/// @param environment `NAME=value` entries added to the environment.
/// @return Exit status and output.
/// @throws std::runtime_error If the helper cannot be waited for.
alfs::core::SubprocessResult run_helper(const fs::path &helper, std::vector<std::string> arguments,
                                        std::vector<std::string> environment)
{
    std::vector<std::string> argv = {helper.string()};
    argv.insert(argv.end(), arguments.begin(), arguments.end());
    return alfs::core::run_subprocess({.argv = argv, .environment = std::move(environment)});
}

/// @brief Checks the 32-bit preload libraries alfs-next built inside a 32-bit program: on the
///        host, and in the chroot of an i586 plan through the jail.
/// @param root Test directory.
/// @throws std::runtime_error If a check fails.
void check_x86_32_programs(const fs::path &root)
{
    const fs::path recorder = alfs::runner::ownership_recorder_path(TargetAbi::Ia32);
    const fs::path machine_shim = alfs::runner::machine_name_shim_path();
    if (recorder.empty() || machine_shim.empty())
    {
        alfs::test::skip_check("the 32-bit preload libraries, which alfs-next builds when its C "
                               "compiler links 32-bit x86 programs (gcc-multilib)");
        return;
    }
    const fs::path helper = compile_x86_32_helper(root);
    if (helper.empty())
    {
        alfs::test::skip_check("cc -m32, which links 32-bit x86 programs (gcc-multilib)");
        return;
    }
    const std::string preload_shim = "LD_PRELOAD=" + machine_shim.string();
    const std::string machine = host_machine();
    const auto helper_uname = [&](std::vector<std::string> environment)
    {
        return run_helper(helper, {"uname"}, std::move(environment)).output;
    };
    require(helper_uname({preload_shim, "ALFS_UNAME_MACHINE=i586"}) == "i586\n",
            "the machine name shim renames the machine of a 32-bit program");
    require(helper_uname({preload_shim, "ALFS_UNAME_MACHINE=i5;86"}) == machine + "\n" &&
                helper_uname({preload_shim, "ALFS_UNAME_MACHINE=" + std::string(65, 'i')}) ==
                    machine + "\n" &&
                helper_uname({preload_shim}) == machine + "\n",
            "only a short plain machine name replaces the kernel's");

    write_text(root / "owned", "");
    const alfs::core::SubprocessResult chowned =
        run_helper(helper, {"chown", (root / "owned").string(), "0", "0"},
                   {"LD_PRELOAD=" + recorder.string(),
                    "ALFS_OWNERSHIP_LOG=" + (root / "host-ownership.tsv").string()});
    require(chowned.exit_code == 0 && read_text(root / "host-ownership.tsv") ==
                                          fs::canonical(root / "owned").string() + "\t0\t0\n",
            "the 32-bit recorder records what a 32-bit program changes: " + chowned.output);

    const fs::path rootfs = root / "x86-32";
    test_helpers::prepare_chroot_bash(rootfs);
    fs::create_directories(rootfs / "usr/bin");
    fs::copy_file(helper, rootfs / "usr/bin/x86-32-helper");
    test_helpers::copy_runtime_dependencies(rootfs, helper);
    write_text(rootfs / "owned", "");
    NamespaceJail jail(rootfs, OwnershipRecording::Rootfs);
    jail.set_target_arch("i586");
    const std::string output =
        run_captured(jail, ExecContext::ChrootRoot,
                     "/usr/bin/x86-32-helper uname && /usr/bin/x86-32-helper chown /owned 0 5",
                     root / "x86-32.log");
    require(output.find("i586\n") != std::string::npos,
            "a 32-bit program in the chroot of an i586 plan sees the machine i586: " + output);
    const std::vector<std::string> owners = read_lines(rootfs / alfs::runner::kOwnershipMapPath);
    require(std::ranges::count(owners, "/owned\t0\t5") == 1,
            "the jail's 32-bit recorder records the owner a 32-bit program set");
    jail.set_target_arch("i686");
    const std::string i686_output = run_captured(
        jail, ExecContext::ChrootUnprivileged, "/usr/bin/x86-32-helper uname", root / "x86-32.log");
    require(i686_output == "i686\n",
            "a 32-bit program in the chroot of an i686 plan sees the machine i686: " + i686_output);
}

/// @brief Runs the checks that need real Bubblewrap sandboxes (`--real-sandbox`).
/// @param cases Runs and reports the cases.
/// @return The cases' result (CaseRunner::finish()), alfs::test::kSkipExitCode on a host that
///         builds no 32-bit x86.
/// @throws std::runtime_error If the test directory cannot be created.
int run_real_sandbox_checks(alfs::test::CaseRunner &cases)
{
    if (alfs::runner::target_abi_for_arch("i686") != TargetAbi::Ia32)
    {
        std::cout << "Only an x86_64 alfs-next builds 32-bit x86 systems.\n";
        return alfs::test::kSkipExitCode;
    }
    const alfs::test::TempDir directory("alfs-ia32-sandbox");
    cases.run("real_personality", [&] { check_real_personality(directory.path()); });
    cases.run("executor_plan_and_programs",
              [&]
              {
                  if (check_executor_plan(directory.path()))
                      check_x86_32_programs(directory.path());
                  else
                      alfs::test::skip_check(
                          "the 32-bit preload libraries, which alfs-next builds when its C "
                          "compiler links 32-bit x86 programs (gcc-multilib)");
              });
    return cases.finish();
}

/// @brief Runs the checks that need no sandbox: a fake Bubblewrap and fake libraries.
/// @param cases Runs and reports the cases.
/// @return The cases' result (CaseRunner::finish()), alfs::test::kSkipExitCode on a host that
///         builds no 32-bit x86.
/// @throws std::runtime_error If the fake libraries cannot be written, or this alfs-next runs
///         32-bit x86 programs on a host other than x86_64.
int run_fake_sandbox_checks(alfs::test::CaseRunner &cases)
{
    const alfs::test::TempDir directory("alfs-ia32-builds");
    if (alfs::runner::target_abi_for_arch("i686") != TargetAbi::Ia32)
    {
        require(alfs::runner::target_abi_for_arch("i586") == TargetAbi::Native,
                "only an x86_64 alfs-next runs 32-bit x86 programs");
        std::cout << "Only an x86_64 alfs-next builds 32-bit x86 systems.\n";
        return alfs::test::kSkipExitCode;
    }
    // Before the first 32-bit run: the jail looks the libraries up once per process.
    const fs::path recorder = directory / "lib32" / "chown.so";
    const fs::path machine_shim = directory / "lib32" / "uname.so";
    fs::create_directories(recorder.parent_path());
    alfs::test::write_elf_library_header(recorder, true);
    alfs::test::write_elf_library_header(machine_shim, true);
    ::setenv("ALFS_CHOWN_SHIM32", recorder.c_str(), 1);
    ::setenv("ALFS_UNAME_SHIM32", machine_shim.c_str(), 1);
    cases.run("target_abi", [&] { check_target_abi(directory / "abi"); });
    cases.run("fake_sandbox",
              [&] { check_fake_sandbox(directory.path(), recorder, machine_shim); });
    cases.run("preload_behind_usr_link", [&]
              { check_preload_behind_usr_link(directory / "usr-link", recorder, machine_shim); });
    cases.run("executor_options", [&] { check_executor_options(directory.path()); });
    return cases.finish();
}

/// @brief Tells whether the program was started with an option.
/// @param argc Argument count of main().
/// @param argv Arguments of main().
/// @param option The option.
/// @return True when an argument after the program name is @p option.
bool has_option(int argc, char **argv, std::string_view option)
{
    const std::span<char *> arguments(argv, static_cast<std::size_t>(argc));
    return std::ranges::any_of(arguments | std::views::drop(1),
                               [option](const char *argument) { return argument == option; });
}
} // namespace

/// @brief Verifies 32-bit x86 builds: the personality and the preload libraries of each
///        context, the executor's refusals, and the 32-bit libraries inside 32-bit programs.
/// @param argc Argument count.
/// @param argv kRealSandboxOption runs the checks that start Bubblewrap; other arguments are
///             case filters and `--list` (see alfs::test::CaseRunner).
/// @return Zero when every selected case passes, one when a case fails,
///         alfs::test::kSkipExitCode when the host builds no 32-bit x86 or the filter selects
///         no case.
int main(int argc, char **argv)
{
    try
    {
        alfs::test::CaseRunner cases(argc, argv);
        if (has_option(argc, argv, kRealSandboxOption))
            return run_real_sandbox_checks(cases);
        return run_fake_sandbox_checks(cases);
    }
    catch (const std::exception &error)
    {
        std::cerr << error.what() << "\n";
        return 1;
    }
}
