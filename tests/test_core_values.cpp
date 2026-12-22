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

#include "TestSupport.hpp"

namespace
{
using alfs::test::require;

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
    require(alfs::core::json_text(object, 2) == object.dump(2), "json_text is dump(indent)");
}

/// @brief Checks is_valid_utf8(), set_json_bytes(), and json_bytes() with file names that are
///        not UTF-8.
/// @throws std::runtime_error If a result is wrong.
void test_exact_bytes()
{
    using alfs::core::is_valid_utf8;
    using alfs::core::json_bytes;
    require(is_valid_utf8("") && is_valid_utf8("plain") && is_valid_utf8("caf\xc3\xa9") &&
                is_valid_utf8("\xf0\x9f\x93\xa6") && is_valid_utf8("\xef\xbf\xbd"),
            "ASCII and well-formed sequences are UTF-8");
    require(!is_valid_utf8("caf\xe9") && !is_valid_utf8("\xc3") && !is_valid_utf8("\x80") &&
                !is_valid_utf8("\xff"),
            "Latin-1, a cut-short sequence, a lone continuation byte, and 0xff are not UTF-8");
    require(!is_valid_utf8("\xc0\xaf") && !is_valid_utf8("\xe0\x80\xaf") &&
                !is_valid_utf8("\xed\xa0\x80") && !is_valid_utf8("\xf4\x90\x80\x80"),
            "overlong forms, surrogates, and code points above U+10FFFF are not UTF-8");

    nlohmann::json object = nlohmann::json::object();
    alfs::core::set_json_bytes(object, "path", "/usr/bin/plain");
    require(object == nlohmann::json{{"path", "/usr/bin/plain"}}, "UTF-8 is stored as it is");
    const std::string latin1 = "/usr/share/caf\xe9";
    alfs::core::set_json_bytes(object, "path", latin1);
    require(object["path"] == "/usr/share/caf\xef\xbf\xbd" &&
                object["path_hex"] == "2f7573722f73686172652f636166e9",
            "other bytes are stored as readable text and as exact hex");
    require(json_bytes(object, "path") == latin1 &&
                json_bytes(nlohmann::json::parse(object.dump()), "path") == latin1,
            "the exact bytes are read back, also from the serialized text");
    object["path_hex"] = "2f7";
    require(json_bytes(object, "path") == "/usr/share/caf\xef\xbf\xbd",
            "an odd number of hex digits falls back to the text");
    object["path_hex"] = "zz";
    require(json_bytes(object, "path") == "/usr/share/caf\xef\xbf\xbd",
            "a non-digit falls back to the text");
    require(json_bytes(object, "missing", "fallback") == "fallback", "a missing member");
}
} // namespace

/// @brief Runs the core value tests.
/// @param argc Argument count.
/// @param argv Case filters and `--list` (see alfs::test::CaseRunner).
/// @return Zero when every selected case passes, one when a case fails, kSkipExitCode
///         when the filter selects no case.
int main(int argc, char **argv)
{
    alfs::test::CaseRunner cases(argc, argv);
    cases.run("normal_path", test_normal_path);
    cases.run("is_same_or_below", test_is_same_or_below);
    cases.run("json_values", test_json_values);
    cases.run("exact_bytes", test_exact_bytes);
    return cases.finish();
}
