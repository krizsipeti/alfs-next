// Build events of `Executor::PlanRun` (see docs/events.md "Machine-readable events").
#include "alfs/core/JsonValues.hpp"
#include "alfs/runner/BuildControl.hpp"
#include "alfs/runner/BuildStatus.hpp"
#include "alfs/runner/EventStream.hpp"
#include "alfs/runner/Executor.hpp"

#include <nlohmann/json.hpp>

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>

#include "ExecutorDetail.hpp"

namespace alfs::runner
{
namespace
{
/// @brief Adds the metrics an earlier run measured to the event of a skipped node.
///
/// @details A node that `--resume` skips keeps its checkpoint entry, so its
/// time, memory, disk change, and log stay visible; `previous` marks them as
/// earlier measurements.
///
/// @param previous Checkpoint entry of the node from the earlier run.
/// @param log Package log the earlier run wrote.
/// @param result Event to extend.
/// @throws None.
void add_previous_metrics(const nlohmann::json &previous, const std::filesystem::path &log,
                          nlohmann::json &result)
{
    if (!previous.is_object())
    {
        return;
    }
    bool measured = false;
    for (const char *key : {"elapsed_seconds", "peak_rss_kb", "disk_delta_mb"})
    {
        if (const auto value = previous.find(key); value != previous.end() && value->is_number())
        {
            result[std::string_view(key) == "elapsed_seconds" ? "seconds" : key] = *value;
            measured = true;
        }
    }
    std::error_code error;
    if (std::filesystem::is_regular_file(log, error))
    {
        result["log"] = log.string();
    }
    if (measured)
    {
        result["previous"] = true;
    }
}
} // namespace

/// @brief Writes `build_started` with the plan's nodes and their checkpoint status.
///
/// @details The node list lets a reader (the menu's build dashboard) show every
/// package before it runs, and `status` marks the nodes a resumed run skips.
/// @throws None.
void Executor::PlanRun::emit_build_started() const
{
    EventStream &events = EventStream::process();
    if (!events.is_open())
    {
        return;
    }
    nlohmann::json nodes = nlohmann::json::array();
    for (const std::string &node_id : plan_.execution_order)
    {
        const core::PackageNode &node = plan_.nodes.at(node_id);
        std::string status = "pending";
        const auto state = progress_.packages.find(node_id);
        if (state != progress_.packages.end() && state->is_object())
        {
            status = state->value("status", status);
        }
        nodes.push_back({{"id", node_id},
                         {"name", node.name},
                         {"estimated_sbu", node.estimated_sbu},
                         {"status", status}});
    }
    events.emit({{"event", "build_started"},
                 {"rootfs", opts_.rootfs_dir.string()},
                 {"log_dir", opts_.log_dir.string()},
                 {"resume", opts_.resume},
                 {"dry_run", opts_.dry_run},
                 {"estimated_disk_mb", plan_.total_estimated_disk_mb()},
                 {"nodes", std::move(nodes)}});
}

/// @brief Writes `package_started` for a node that is about to be built.
/// @param run Node state; its package log path is empty in a dry run.
/// @throws None.
void Executor::PlanRun::emit_package_started(const NodeRun &run)
{
    EventStream &events = EventStream::process();
    if (events.is_open())
    {
        events.emit({{"event", "package_started"},
                     {"node_id", run.node_id},
                     {"name", run.node.name},
                     {"estimated_sbu", run.node.estimated_sbu},
                     {"log", run.package_log_path.string()}});
    }
}

/// @brief Keeps the result event of a node until the progress tracking has counted it.
/// @param run Node state with its metrics (`elapsed_seconds`, `peak_rss_kb`, `disk_delta_mb`);
///        a skipped node reports the metrics of its checkpoint entry.
/// @param event `package_finished`, `package_failed`, or `package_skipped`.
/// @throws None.
void Executor::PlanRun::record_node_result(const NodeRun &run, std::string_view event)
{
    nlohmann::json result = {{"event", std::string(event)},
                             {"node_id", run.node_id},
                             {"name", run.node.name},
                             {"estimated_sbu", run.node.estimated_sbu}};
    if (event == "package_skipped")
    {
        add_previous_metrics(run.previous_state, package_log_path(opts_.log_dir, run.node_id),
                             result);
    }
    else
    {
        result["seconds"] = core::json_int64(run.state, "elapsed_seconds");
        result["log"] = run.package_log_path.string();
        for (const char *key : {"peak_rss_kb", "disk_delta_mb"})
        {
            if (run.state.contains(key))
            {
                result[key] = run.state[key];
            }
        }
        if (run.rootfs_bytes_after > 0)
        {
            result["rootfs_mb"] = static_cast<double>(run.rootfs_bytes_after) / (1024.0 * 1024.0);
        }
    }
    if (event == "package_failed")
    {
        result["stopped"] = build_stop_requested();
    }
    node_result_ = std::move(result);
}

/// @brief Writes the kept result event, adding the measured SBU of a built node.
/// @throws None.
void Executor::PlanRun::emit_node_result()
{
    EventStream &events = EventStream::process();
    if (node_result_.is_null() || !events.is_open() || !progress_display_)
    {
        return;
    }
    const std::optional<double> seconds_per_sbu = progress_display_->seconds_per_sbu();
    const std::int64_t seconds = core::json_int64(node_result_, "seconds");
    if (seconds_per_sbu && *seconds_per_sbu > 0.0 && seconds > 0)
    {
        node_result_["sbu"] = static_cast<double>(seconds) / *seconds_per_sbu;
    }
    events.emit(std::move(node_result_));
    node_result_ = nullptr;
}

} // namespace alfs::runner
