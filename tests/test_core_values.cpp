/// @file test_core_values.cpp
/// @brief Path containment (`Paths`) and tolerant JSON reads (`JsonValues`).

#include "alfs/core/JsonValues.hpp"
#include "alfs/core/Paths.hpp"

#include <nlohmann/json.hpp>

#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <string>

namespace
{
/// @brief Fails the test with a message when a condition is false.
/// @param condition Checked condition.
/// @param message Description of the expectation.
/// @throws std::runtime_error If @p condition is false.
void require(bool condition, const std::string &message)
{
    if (!condition)
        throw std::runtime_error(message);
}

/// @brief Checks normal_path() and absolute_normal_path().
/// @throws std::runtime_error If a result is wrong.
void test_normal_path()
{
    using alfs::core::normal_path;
    require(normal_path("/mnt/lfs/") == "/mnt/lfs", "a trailing separator is dropped");
    require(normal_path("/mnt//lfs/./usr/../etc") == "/mnt/lfs/etc", "dots and doubles go");
    require(normal_path("/") == "/", "the root stays the root");
    require(normal_path("").empty(), "an empty path stays empty");
    require(normal_path("a/b/../") == "a", "relative paths are normalized too");
    require(alfs::core::absolute_normal_path("x/").is_absolute() &&
                alfs::core::absolute_normal_path("x/").filename() == "x",
            "absolute_normal_path resolves against the working directory");
}

/// @brief Checks is_same_or_below() at its edges.
/// @throws std::runtime_error If a result is wrong.
void test_is_same_or_below()
{
    using alfs::core::is_same_or_below;
    require(is_same_or_below("/mnt/lfs", "/mnt/lfs"), "a path is below itself");
    require(is_same_or_below("/mnt/lfs/usr/bin", "/mnt/lfs/"), "a trailing separator is ignored");
    require(is_same_or_below("/mnt/lfs/", "/mnt/lfs"), "on either side");
    require(!is_same_or_below("/mnt/lfsx", "/mnt/lfs"), "a longer name is no child");
    require(!is_same_or_below("/mnt", "/mnt/lfs"), "a parent is not below its child");
    require(!is_same_or_below("/mnt/lfs/../etc", "/mnt/lfs"), "'..' is resolved first");
    require(is_same_or_below("/mnt/lfs/a/../b", "/mnt/lfs"), "'..' inside stays inside");
    require(is_same_or_below("/anything", "/"), "everything is below the root");
    require(!is_same_or_below("/mnt/lfs", ""), "an empty prefix never matches");
    require(!is_same_or_below("mnt/lfs", "/mnt"), "relative is not below absolute");
    require(is_same_or_below("a/b", "a"), "relative paths compare component-wise");
}

/// @brief Checks json_string(), json_bool() and json_int64() with wrong types.
/// @throws std::runtime_error If a result is wrong.
void test_json_values()
{
    using alfs::core::json_bool;
    using alfs::core::json_int64;
    using alfs::core::json_string;
    const nlohmann::json object = {{"name", "bash"},
                                   {"number", 42},
                                   {"negative", -3},
                                   {"flag", true},
                                   {"text_number", "42"},
                                   {"float", 1.5},
                                   {"huge", std::numeric_limits<std::uint64_t>::max()},
                                   {"null", nullptr},
                                   {"list", {1, 2}}};
    require(json_string(object, "name") == "bash", "a string is read");
    require(json_string(object, "number", "x") == "x", "a number is no string");
    require(json_string(object, "missing", "fallback") == "fallback", "a missing member");
    require(json_string(nlohmann::json::array({"a"}), "name", "f") == "f", "an array is no object");
    require(json_string(nlohmann::json("text"), "name").empty(), "a string is no object");
    require(json_bool(object, "flag"), "a boolean is read");
    require(json_bool(object, "number", true), "a number is no boolean");
    require(!json_bool(object, "null"), "null is no boolean");
    require(json_int64(object, "number") == 42 && json_int64(object, "negative") == -3,
            "integers are read");
    require(json_int64(object, "text_number", 7) == 7, "a numeric string is no integer");
    require(json_int64(object, "float", 7) == 7, "a fraction is no integer");
    require(json_int64(object, "huge", 7) == 7, "an unsigned value beyond int64 falls back");
    require(json_int64(object, "list", 7) == 7, "a list is no integer");
    require(json_int64(nlohmann::json(nullptr), "number", 7) == 7, "null is no object");
}
} // namespace

/// @brief Runs the core value tests.
/// @return Zero on success, one on failure.
int main()
{
    try
    {
        test_normal_path();
        test_is_same_or_below();
        test_json_values();
    }
    catch (const std::exception &error)
    {
        std::cerr << "FAILED: " << error.what() << '\n';
        return EXIT_FAILURE;
    }
    std::cout << "Core value tests passed\n";
    return EXIT_SUCCESS;
}
