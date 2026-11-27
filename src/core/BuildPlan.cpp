#include "alfs/core/BuildPlan.hpp"
#include <fstream>

namespace alfs::core
{
    void save_build_plan(const BuildPlan &plan, const std::filesystem::path &path)
    {
        std::ofstream out(path);
        if (!out)
        {
            throw std::runtime_error("Cannot write build plan to: " + path.string());
        }
        nlohmann::json j = plan;
        out << j.dump(2) << "\n";
    }

    BuildPlan load_build_plan(const std::filesystem::path &path)
    {
        std::ifstream in(path);
        if (!in)
        {
            throw std::runtime_error("Cannot open build plan: " + path.string());
        }
        nlohmann::json j;
        in >> j;
        return j.get<BuildPlan>();
    }
} // namespace alfs::core
