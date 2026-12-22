#include "alfs/tui/BuildPreflight.hpp"

#include "alfs/core/JsonValues.hpp"
#include "alfs/runner/HostTools.hpp"
#include "alfs/runner/NamespaceJail.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstddef>
#include <iomanip>
#include <set>
#include <sstream>
#include <system_error>
#include <utility>

namespace alfs::tui
{

namespace
{
/// @brief Formats MiB as `12.3 GB` (or `850 MB`).
/// @param megabytes Size in MiB.
/// @return Text.
/// @throws None.
std::string format_size_mb(double megabytes)
{
    std::ostringstream out;
    if (megabytes >= 1024.0)
    {
        out << std::fixed << std::setprecision(1) << megabytes / 1024.0 << " GB";
    }
    else
    {
        out << std::llround(megabytes) << " MB";
    }
    return out.str();
}

/// @brief Checks the build plan.
/// @param plan Freshness of the plan.
/// @return Plan check.
/// @throws None.
PreflightCheck plan_check(const core::PlanFreshness &plan)
{
    PreflightCheck check{.label = "Build plan", .level = CheckLevel::Ok, .detail = "", .fix = ""};
    const std::string totals = std::to_string(plan.node_count) + " packages, " +
                               format_size_mb(plan.estimated_disk_mb) + " estimated";
    switch (plan.state)
    {
    case core::PlanState::Missing:
        check.level = CheckLevel::Blocking;
        check.detail = "no plan";
        check.fix = "Run plan first.";
        break;
    case core::PlanState::Unreadable:
        check.level = CheckLevel::Blocking;
        check.detail = plan.reasons.empty() ? "unreadable" : plan.reasons.front();
        check.fix = "Run plan again.";
        break;
    case core::PlanState::Stale:
        check.level = CheckLevel::Warning;
        check.detail = "stale: " + (plan.reasons.empty() ? std::string{} : plan.reasons.front());
        check.fix = "Run plan again, or start anyway to build the old plan.";
        break;
    case core::PlanState::Untracked:
        check.level = CheckLevel::Warning;
        check.detail = "made by an older alfs-builder; freshness unknown (" + totals + ")";
        check.fix = "Run plan again to be sure it matches distro.toml.";
        break;
    default:
        check.detail = "fresh, " + totals;
        break;
    }
    return check;
}

/// @brief Checks the host tools from the `doctor` result.
/// @param inputs Findings.
/// @return Host tools check.
/// @throws None.
PreflightCheck doctor_check(const PreflightInputs &inputs)
{
    const DoctorResult &doctor = inputs.doctor;
    PreflightCheck check{.label = "Host tools", .level = CheckLevel::Ok, .detail = "", .fix = ""};
    if (!doctor.finished)
    {
        check.level = CheckLevel::Pending;
        check.detail = "checking (doctor)...";
        return check;
    }
    if (doctor.failed > 0)
    {
        std::string labels;
        for (const std::string &label : doctor.failed_labels)
        {
            labels += (labels.empty() ? "" : ", ") + label;
        }
        check.level = inputs.skip_tool_check ? CheckLevel::Warning : CheckLevel::Blocking;
        check.detail = std::to_string(doctor.failed) + " missing: " + labels;
        check.fix = "Install them (run doctor for details).";
        return check;
    }
    if (doctor.warnings > 0)
    {
        check.level = CheckLevel::Warning;
        check.detail = std::to_string(doctor.warnings) + " warnings from doctor";
        check.fix = "Run doctor for details.";
        return check;
    }
    check.detail = "doctor found everything";
    return check;
}

/// @brief Checks the free disk space against the remaining estimate.
/// @param inputs Findings.
/// @return Disk check.
/// @throws None.
PreflightCheck disk_check(const PreflightInputs &inputs)
{
    PreflightCheck check{.label = "Disk space", .level = CheckLevel::Ok, .detail = "", .fix = ""};
    if (!inputs.free_bytes)
    {
        check.level = CheckLevel::Warning;
        check.detail = "free space unknown";
        return check;
    }
    const double free_mb = static_cast<double>(*inputs.free_bytes) / (1024.0 * 1024.0);
    check.detail = format_size_mb(free_mb) + " free, about " + format_size_mb(inputs.needed_mb) +
                   " still to install";
    if (free_mb < inputs.needed_mb)
    {
        check.level = CheckLevel::Warning;
        check.fix = "Free some space or choose another --rootfs.";
    }
    return check;
}

/// @brief Checks whether the plan's sources are downloaded.
/// @param inputs Findings.
/// @return Sources check.
/// @throws None.
PreflightCheck sources_check(const PreflightInputs &inputs)
{
    PreflightCheck check{.label = "Sources", .level = CheckLevel::Ok, .detail = "", .fix = ""};
    if (inputs.sources_missing == 0)
    {
        check.detail = "all " + std::to_string(inputs.sources_total) + " files present";
        return check;
    }
    check.level = CheckLevel::Warning;
    check.detail = std::to_string(inputs.sources_missing) + " of " +
                   std::to_string(inputs.sources_total) + " files not downloaded yet";
    check.fix = "Run prefetch, or let the build download them.";
    return check;
}
} // namespace

std::vector<PreflightCheck> evaluate_preflight(const PreflightInputs &inputs)
{
    std::vector<PreflightCheck> checks = {plan_check(inputs.plan)};
    PreflightCheck other{
        .label = "Other build", .level = CheckLevel::Ok, .detail = "none running", .fix = ""};
    if (inputs.running_pid)
    {
        other.level = CheckLevel::Blocking;
        other.detail =
            "a build is running" + (*inputs.running_pid > 0
                                        ? " (pid " + std::to_string(*inputs.running_pid) + ")"
                                        : std::string{});
        other.fix = "Wait for it, stop it, or attach to it (a).";
    }
    checks.push_back(other);
    PreflightCheck root{.label = "Root password", .level = CheckLevel::Ok, .detail = "", .fix = ""};
    if (inputs.root_password_problem.empty())
    {
        root.detail = "set, or not needed for this plan";
    }
    else
    {
        // A dry run builds nothing, so it only warns.
        root.level = inputs.dry_run ? CheckLevel::Warning : CheckLevel::Blocking;
        root.detail = "not set; the new system's root account would have no usable password";
        root.fix = "Set it under Settings -> Users & Passwords.";
    }
    checks.push_back(root);
    if (inputs.dry_run)
    {
        checks.push_back({.label = "Host tools",
                          .level = CheckLevel::Ok,
                          .detail = "not needed for a dry run",
                          .fix = ""});
        return checks;
    }
    checks.push_back(doctor_check(inputs));
    checks.push_back(disk_check(inputs));
    checks.push_back(sources_check(inputs));
    return checks;
}

std::vector<std::string> preflight_doctor_arguments(std::string_view target_arch)
{
    std::vector<std::string> arguments = {"doctor"};
    if (target_arch.empty() || runner::target_abi_for_arch(target_arch) != runner::TargetAbi::Ia32)
    {
        return arguments;
    }
    std::set<runner::ToolFeature> features = runner::HostCheckOptions{}.features;
    features.insert(runner::ToolFeature::Ia32);
    for (const runner::ToolFeature feature : features)
    {
        arguments.emplace_back("--feature");
        arguments.emplace_back(runner::tool_feature_name(feature));
    }
    return arguments;
}

std::optional<PreflightCheck> first_blocking_check(const std::vector<PreflightCheck> &checks)
{
    const auto found = std::ranges::find(checks, CheckLevel::Blocking, &PreflightCheck::level);
    return found == checks.end() ? std::nullopt : std::optional<PreflightCheck>(*found);
}

std::size_t warning_count(const std::vector<PreflightCheck> &checks)
{
    return static_cast<std::size_t>(
        std::ranges::count(checks, CheckLevel::Warning, &PreflightCheck::level));
}

std::pair<std::size_t, std::size_t>
count_missing_sources(const core::BuildPlan &plan,
                      const std::vector<std::filesystem::path> &directories)
{
    std::set<std::string> names;
    for (const auto &[id, node] : plan.nodes)
    {
        for (const core::SourceArtifact &artifact : node.artifacts)
        {
            if (!artifact.filename.empty())
            {
                names.insert(artifact.filename);
            }
        }
    }
    std::size_t missing = 0;
    for (const std::string &name : names)
    {
        const bool present = std::ranges::any_of(
            directories,
            [&name](const std::filesystem::path &directory)
            {
                std::error_code error;
                return !directory.empty() && std::filesystem::exists(directory / name, error);
            });
        missing += present ? 0 : 1;
    }
    return {names.size(), missing};
}

double remaining_disk_mb(const core::BuildPlan &plan, const nlohmann::json &checkpoint_packages)
{
    double total = 0.0;
    for (const std::string &id : plan.execution_order)
    {
        const bool completed = checkpoint_packages.is_object() &&
                               checkpoint_packages.contains(id) &&
                               checkpoint_packages[id].is_object() &&
                               core::json_string(checkpoint_packages[id], "status") == "completed";
        if (!completed)
        {
            total += plan.nodes.at(id).estimated_disk_mb;
        }
    }
    return total;
}

std::optional<std::uintmax_t> free_space_for(const std::filesystem::path &path)
{
    std::error_code error;
    std::filesystem::path existing = std::filesystem::absolute(path, error);
    while (!existing.empty() && !std::filesystem::exists(existing, error))
    {
        if (existing == existing.parent_path())
        {
            break;
        }
        existing = existing.parent_path();
    }
    const std::filesystem::space_info space = std::filesystem::space(existing, error);
    if (error)
    {
        return std::nullopt;
    }
    return space.available;
}

std::vector<PlanNodeChoice> filter_plan_nodes(const std::vector<PlanNodeChoice> &nodes,
                                              const std::string &query)
{
    const auto lower = [](std::string text)
    {
        std::ranges::transform(text, text.begin(), [](unsigned char character)
                               { return static_cast<char>(std::tolower(character)); });
        return text;
    };
    const std::string needle = lower(query);
    std::vector<PlanNodeChoice> result;
    for (const PlanNodeChoice &node : nodes)
    {
        if (needle.empty() || lower(node.id).find(needle) != std::string::npos ||
            lower(node.name).find(needle) != std::string::npos)
        {
            result.push_back(node);
        }
    }
    return result;
}

std::vector<std::string> resume_arguments(const std::vector<std::string> &argv)
{
    std::vector<std::string> result;
    std::optional<std::size_t> build_index;
    bool has_resume = false;
    for (std::size_t index = 1; index < argv.size(); ++index)
    {
        const std::string &argument = argv[index];
        if (argument == "--events" || argument == "--break-at")
        {
            ++index; // skip the value
            continue;
        }
        if (argument.starts_with("--events=") || argument.starts_with("--break-at="))
        {
            continue;
        }
        if (!build_index && argument == "build")
        {
            build_index = result.size();
        }
        has_resume = has_resume || (build_index && argument == "--resume");
        result.push_back(argument);
    }
    if (!build_index)
    {
        return {};
    }
    if (!has_resume)
    {
        result.insert(result.begin() + static_cast<std::ptrdiff_t>(*build_index) + 1, "--resume");
    }
    return result;
}

} // namespace alfs::tui
