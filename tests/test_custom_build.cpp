#include "alfs/core/BuildStep.hpp"
#include "alfs/core/BuildSystemGuess.hpp"
#include "alfs/core/CustomBuild.hpp"
#include "alfs/core/CustomRecipe.hpp"
#include "alfs/core/CustomSource.hpp"

#include <exception>
#include <filesystem>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "TestSupport.hpp"

namespace
{
using alfs::core::CommandRole;
using alfs::core::CustomBuildSystem;
using alfs::test::require;

/// @brief Runs a function and returns the message of the exception it throws.
/// @param body Function expected to throw.
/// @return The message, or empty when nothing was thrown.
/// @throws None.
std::string error_of(const std::function<void()> &body)
{
    try
    {
        body();
    }
    catch (const std::exception &error)
    {
        return error.what();
    }
    return {};
}

/// @brief Checks that a function throws a message containing a text.
/// @param body Function expected to throw.
/// @param expected Part of the message.
/// @param label What is checked.
/// @throws std::runtime_error If nothing is thrown or the message differs.
void require_error(const std::function<void()> &body, std::string_view expected,
                   std::string_view label)
{
    const std::string message = error_of(body);
    require(message.find(expected) != std::string::npos, std::string(label) + ": expected '" +
                                                             std::string(expected) + "', got '" +
                                                             message + "'");
}

/// @brief Joins the commands of every step, one per line, with the role in front.
/// @param steps Build steps.
/// @return Text such as `configure: meson setup ...`.
/// @throws std::bad_alloc If memory runs out.
std::string describe_steps(const std::vector<alfs::core::BuildStep> &steps)
{
    std::string text;
    for (const alfs::core::BuildStep &step : steps)
    {
        const std::string role = step.role == CommandRole::Configure ? "configure"
                                 : step.role == CommandRole::Build   ? "build"
                                 : step.role == CommandRole::Test    ? "test"
                                 : step.role == CommandRole::Install ? "install"
                                                                     : "post";
        for (const std::string &command : step.commands)
        {
            text += role;
            text += step.allow_failure ? "?: " : ": ";
            text += command;
            text += '\n';
        }
    }
    return text;
}

/// @brief Checks the steps of every build template.
/// @throws std::runtime_error If a template's commands or roles differ.
void test_templates()
{
    const alfs::core::CustomBuild meson{.system = CustomBuildSystem::Meson,
                                        .configure_args = {"-D docs=false"},
                                        .pre_commands = {"sed -i 's/a/b/' meson.build"},
                                        .post_commands = {"install -m644 x.conf /etc"}};
    require(describe_steps(alfs::core::custom_build_steps(meson)) ==
                "configure: sed -i 's/a/b/' meson.build\n"
                "configure: meson setup build --prefix=/usr --buildtype=release -D docs=false\n"
                "build: ninja -C build\n"
                "test?: ninja -C build test\n"
                "install: ninja -C build install\n"
                "post: install -m644 x.conf /etc\n",
            "meson template with pre and post commands");
    const std::string cmake =
        describe_steps(alfs::core::custom_build_steps({.system = CustomBuildSystem::CMake,
                                                       .configure_args = {"-D GUI=OFF"},
                                                       .pre_commands = {},
                                                       .post_commands = {}}));
    require(cmake.starts_with("configure: cmake -S . -B build -G Ninja -D "
                              "CMAKE_INSTALL_PREFIX=/usr -D CMAKE_BUILD_TYPE=Release -W no-dev "
                              "-D GUI=OFF\n") &&
                cmake.find("post:") == std::string::npos,
            "cmake template: " + cmake);
    require(describe_steps(alfs::core::custom_build_steps({.system = CustomBuildSystem::Autoreconf,
                                                           .configure_args = {},
                                                           .pre_commands = {},
                                                           .post_commands = {}})) ==
                "configure: autoreconf -fiv\n"
                "configure: ./configure --prefix=/usr --sysconfdir=/etc --localstatedir=/var "
                "--disable-static\n"
                "build: make\ntest?: make check\ninstall: make install\n",
            "autoreconf template");
    require(describe_steps(alfs::core::custom_build_steps({.system = CustomBuildSystem::Make,
                                                           .configure_args = {"PREFIX=/usr"},
                                                           .pre_commands = {},
                                                           .post_commands = {}})) ==
                "build: make PREFIX=/usr\ninstall: make PREFIX=/usr install\n",
            "make template: no configure and no test step");
    const std::string python =
        describe_steps(alfs::core::custom_build_steps({.system = CustomBuildSystem::Python,
                                                       .configure_args = {},
                                                       .pre_commands = {},
                                                       .post_commands = {}}));
    require(python == "build: pip3 wheel -w dist --no-build-isolation --no-deps --no-cache-dir "
                      "\"$PWD\"\ninstall: pip3 install --no-index --find-links=dist --no-user "
                      "dist/*.whl\n",
            "python template: " + python);
    require(describe_steps(alfs::core::custom_build_steps({.system = CustomBuildSystem::Perl,
                                                           .configure_args = {},
                                                           .pre_commands = {},
                                                           .post_commands = {}})) ==
                "configure: perl Makefile.PL\nbuild: make\ntest?: make test\n"
                "install: make install\n",
            "perl template");
    require(alfs::core::custom_build_tool(CustomBuildSystem::CMake) == "cmake" &&
                alfs::core::custom_build_tool(CustomBuildSystem::Cargo) == "rust" &&
                alfs::core::custom_build_tool(CustomBuildSystem::Meson).empty(),
            "only CMake and Cargo need a package beyond the base system");
    const alfs::core::CustomBuild cargo{.system = CustomBuildSystem::Cargo,
                                        .configure_args = {"--features x"},
                                        .pre_commands = {},
                                        .post_commands = {}};
    require(describe_steps(alfs::core::custom_build_steps(cargo)) ==
                "build: cargo build --release --locked --offline --features x\n"
                "test?: cargo test --release --locked --offline --features x\n"
                "install: cargo install --path . --root /usr --locked --offline --no-track "
                "--target-dir target --features x\n",
            "the cargo template: " + describe_steps(alfs::core::custom_build_steps(cargo)));
}

/// @brief Checks the names of the build systems.
/// @throws std::runtime_error If a name does not read back.
void test_build_system_names()
{
    for (const CustomBuildSystem system : alfs::core::custom_build_systems())
        require(alfs::core::parse_custom_build_system(
                    alfs::core::custom_build_system_name(system)) == system,
                "name of " + std::string(alfs::core::custom_build_system_name(system)));
    require(!alfs::core::parse_custom_build_system("Meson") &&
                !alfs::core::parse_custom_build_system("cargo-c"),
            "unknown names");
    require(alfs::core::custom_build_system_choices() ==
                "'meson', 'cmake', 'autotools', 'autoreconf', 'make', 'python', 'perl', or 'cargo'",
            "choices: " + alfs::core::custom_build_system_choices());
}

/// @brief Guesses the build system of a tree with the given files.
/// @param files File names with their content.
/// @return The guess.
/// @throws std::bad_alloc If memory runs out.
alfs::core::BuildSystemGuess guess(const std::map<std::string, std::string> &files)
{
    std::vector<std::string> names;
    names.reserve(files.size());
    for (const auto &[name, content] : files)
        names.push_back(name);
    return alfs::core::guess_build_system(
        names,
        [&files](std::string_view name) -> std::optional<std::string>
        {
            const auto found = files.find(std::string(name));
            return found == files.end() ? std::nullopt : std::optional(found->second);
        });
}

/// @brief Checks the order in which marker files decide the build system.
/// @throws std::runtime_error If a tree gets another build system.
void test_guess_order()
{
    const std::vector<std::pair<std::map<std::string, std::string>, CustomBuildSystem>> cases = {
        {{{"meson.build", ""}, {"configure", ""}, {"CMakeLists.txt", ""}},
         CustomBuildSystem::Meson},
        {{{"configure", ""}, {"configure.ac", ""}, {"CMakeLists.txt", ""}},
         CustomBuildSystem::Autotools},
        {{{"CMakeLists.txt", ""}, {"configure.ac", ""}}, CustomBuildSystem::CMake},
        {{{"configure.ac", ""}, {"Makefile.am", ""}}, CustomBuildSystem::Autoreconf},
        {{{"configure.in", ""}}, CustomBuildSystem::Autoreconf},
        {{{"pyproject.toml", "[build-system]\nrequires = [\"mesonpy\"]\n"}, {"meson.build", ""}},
         CustomBuildSystem::Python},
        {{{"pyproject.toml", "[project]\nname = \"x\"\n"}}, CustomBuildSystem::Python},
        {{{"setup.py", ""}, {"Makefile", "PREFIX ?= /usr/local\n"}}, CustomBuildSystem::Python},
        {{{"Makefile.PL", ""}}, CustomBuildSystem::Perl},
        {{{"Makefile", ""}}, CustomBuildSystem::Make}};
    for (const auto &[files, expected] : cases)
    {
        const alfs::core::BuildSystemGuess result = guess(files);
        require(result.system == expected,
                "expected " + std::string(alfs::core::custom_build_system_name(expected)) +
                    " for a tree with " + files.begin()->first);
    }
    // pyproject.toml that only configures tools is no Python package.
    const alfs::core::BuildSystemGuess tools =
        guess({{"pyproject.toml", "[tool.black]\nline-length = 100\n"}, {"CMakeLists.txt", ""}});
    require(tools.system == CustomBuildSystem::CMake && tools.evidence == "CMakeLists.txt",
            "a tool-only pyproject.toml");
    const alfs::core::BuildSystemGuess broken =
        guess({{"pyproject.toml", "[build-system"}, {"meson.build", ""}});
    require(broken.system == CustomBuildSystem::Meson && !broken.notes.empty() &&
                broken.notes.front().find("not valid TOML") != std::string::npos,
            "an invalid pyproject.toml is noted and skipped");
    const alfs::core::BuildSystemGuess none = guess({{"README", ""}, {"build.zig", ""}});
    require(!none.system && none.evidence.empty() && none.notes.size() == 1 &&
                none.notes.front().starts_with("build.zig: Zig has no template"),
            "no known build system");
}

/// @brief Checks how a plain Makefile's prefix variable becomes a configure argument.
/// @throws std::runtime_error If the argument or note differs.
void test_make_prefix()
{
    const auto args_of = [](const std::string &makefile)
    {
        return guess({{"Makefile", makefile}}).configure_args;
    };
    require(args_of("CC ?= cc\nPREFIX ?= /usr/local\n") == std::vector<std::string>{"PREFIX=/usr"},
            "PREFIX ?=");
    require(args_of("prefix = /usr/local\nbindir = $(prefix)/bin\n") ==
                std::vector<std::string>{"prefix=/usr"},
            "prefix =");
    require(args_of("export PREFIX := /opt\nprefix = /x\n") ==
                std::vector<std::string>{"PREFIX=/usr"},
            "export PREFIX :=, preferred to prefix");
    require(args_of("override prefix ::= /usr/local\n") == std::vector<std::string>{"prefix=/usr"},
            "override prefix ::=");
    const alfs::core::BuildSystemGuess none =
        guess({{"Makefile", "all:\n\tPREFIX=/usr ./build.sh\nifeq ($(PREFIX),)\nendif\nX == 1\n"}});
    require(none.configure_args == std::vector<std::string>{"PREFIX=/usr"} &&
                none.notes.size() == 1 &&
                none.notes.front().find("assigns no PREFIX or prefix") != std::string::npos,
            "a Makefile without a prefix variable (recipe lines are not assignments)");
    const alfs::core::BuildSystemGuess gnu =
        guess({{"GNUmakefile", "prefix = /usr/local\n"}, {"Makefile", "PREFIX = /x\n"}});
    require(gnu.evidence == "GNUmakefile" && gnu.configure_args.front() == "prefix=/usr",
            "GNUmakefile first, as GNU make reads it");
}

/// @brief Checks the notes about other build systems and network-bound ecosystems.
/// @throws std::runtime_error If a note is missing or noise is added.
void test_guess_notes()
{
    const alfs::core::BuildSystemGuess meson =
        guess({{"meson.build", ""}, {"CMakeLists.txt", ""}, {"Cargo.toml", ""}, {"Makefile", ""}});
    require(meson.system == CustomBuildSystem::Meson && meson.notes.size() == 3 &&
                meson.notes[0] == "also has CMakeLists.txt (build = \"cmake\")" &&
                meson.notes[1] == "also has Cargo.toml (build = \"cargo\")" &&
                meson.notes[2].starts_with("Cargo.toml: Rust crates are downloaded while building"),
            "meson beside CMake and Cargo; a wrapper Makefile is no note");
    const alfs::core::BuildSystemGuess cargo =
        guess({{"Cargo.toml", ""}, {"Cargo.lock", ""}, {"Makefile", ""}});
    require(cargo.system == CustomBuildSystem::Cargo && cargo.evidence == "Cargo.toml" &&
                cargo.notes.empty(),
            "a Rust project with its Cargo.lock");
    const alfs::core::BuildSystemGuess unlocked = guess({{"Cargo.toml", ""}});
    require(unlocked.system == CustomBuildSystem::Cargo && unlocked.notes.size() == 1 &&
                unlocked.notes.front().starts_with("Cargo.toml without Cargo.lock"),
            "a Rust project without Cargo.lock");
    const alfs::core::BuildSystemGuess autotools =
        guess({{"configure", ""}, {"configure.ac", ""}, {"configure.in", ""}});
    require(autotools.notes.empty(), "configure.ac belongs to configure");
    const alfs::core::BuildSystemGuess go = guess({{"go.mod", ""}, {"package.json", ""}});
    require(!go.system && go.notes.size() == 2 && go.notes[0].starts_with("go.mod: Go modules") &&
                go.notes[1].starts_with("package.json: npm packages"),
            "Go and npm notes");
}

/// @brief Reads one recipe from text.
/// @param text Custom packages file content.
/// @return The recipes.
/// @throws std::runtime_error If the text is not valid.
std::vector<alfs::core::CustomRecipe> parse(const std::string &text)
{
    return alfs::core::parse_custom_recipes(text, "custom.toml");
}

/// @brief Checks the build keys of a recipe.
/// @throws std::runtime_error If a recipe is misread or an invalid one accepted.
void test_recipe_build_keys()
{
    const std::vector<alfs::core::CustomRecipe> recipes = parse(R"T(
[[package]]
id = "foo"
build = "meson"
configure_args = ["-D tests=false"]
pre_commands = ["sed -i 1d meson.build"]
post_commands = ["ldconfig"]
)T");
    require(recipes.size() == 1, "one recipe");
    const alfs::core::CustomRecipe &recipe = recipes.front();
    require(recipe.commands.empty() && recipe.build &&
                recipe.build->system == CustomBuildSystem::Meson &&
                recipe.build->configure_args == std::vector<std::string>{"-D tests=false"} &&
                recipe.build->pre_commands.size() == 1 &&
                recipe.build->post_commands == std::vector<std::string>{"ldconfig"},
            "a recipe with a build template");
    const std::string head = "[[package]]\nid = \"foo\"\n";
    const std::vector<std::pair<std::string, std::string>> errors = {
        {"build = \"meson\"\ncommands = [\"make\"]\n", "either 'commands' or 'build'"},
        {"", "needs 'commands' or 'build'"},
        {"build = \"zig\"\n", "'build' must be 'meson', 'cmake'"},
        {"commands = [\"make\"]\nconfigure_args = [\"x\"]\n", "'configure_args' needs 'build'"},
        {"build = \"make\"\ncontext = \"host_cross_user\"\n", "chroot context"},
        {"commands = [\"make\"]\npre_command = [\"x\"]\n", "unknown key 'pre_command'"},
        {"build = 7\n", "'build' must be"},
        {"build = \"make\"\nconfigure_args = \"PREFIX=/usr\"\n",
         "'configure_args' must be an array of strings"}};
    for (const auto &[body, expected] : errors)
        require_error([&] { static_cast<void>(parse(head + body)); }, expected, body);
    require_error([]
                  { static_cast<void>(parse("[[package]]\nid = \"a/b\"\ncommands = [\"x\"]\n")); },
                  "'a/b' is not a valid package ID", "an ID with a slash");
    require(alfs::core::is_valid_custom_package_id("SDL2_image") &&
                alfs::core::is_valid_custom_package_id("gtk+-3.0") &&
                !alfs::core::is_valid_custom_package_id("-x") &&
                !alfs::core::is_valid_custom_package_id("a b") &&
                !alfs::core::is_valid_custom_package_id("custom:x") &&
                !alfs::core::is_valid_custom_package_id(""),
            "package IDs");
}

/// @brief Checks that a written recipe reads back unchanged.
/// @throws std::runtime_error If a field changes on the way.
void test_recipe_text_round_trip()
{
    alfs::core::CustomRecipe recipe;
    recipe.id = "qbittorrent";
    recipe.name = "qBittorrent";
    recipe.menu_path = {"Custom"};
    recipe.required = {"cmake", "custom:libtorrent"};
    const alfs::core::CustomBuild build{.system = CustomBuildSystem::CMake,
                                        .configure_args = {"-D GUI=ON"},
                                        .pre_commands = {R"(sed -i 's/"a\b"/x/' f)"},
                                        .post_commands = {}};
    recipe.build = build;
    alfs::core::CustomSource source;
    source.type = alfs::core::CustomSourceType::GitHub;
    source.repo = "qbittorrent/qBittorrent";
    source.series = "5";
    source.prerelease = true;
    recipe.source = source;
    const std::string text =
        alfs::core::format_custom_recipe(recipe, {"Added by a test.", "Line\nbreak"});
    require(text.starts_with("\n# Added by a test.\n# Line break\n[[package]]\n"),
            "comments come first, one line each: " + text);
    require(text.find("source = { type = \"github\", repo = \"qbittorrent/qBittorrent\", series = "
                      "\"5\", prerelease = true }") != std::string::npos,
            "the source is an inline table: " + text);
    const std::vector<alfs::core::CustomRecipe> recipes = parse(text);
    require(recipes.size() == 1, "one recipe");
    const alfs::core::CustomRecipe &back = recipes[0];
    require(back.id == recipe.id && back.name == recipe.name && back.required == recipe.required &&
                back.menu_path == recipe.menu_path && back.build &&
                back.build->system == CustomBuildSystem::CMake &&
                back.build->configure_args == build.configure_args &&
                back.build->pre_commands == build.pre_commands && back.source &&
                back.source->repo == source.repo && back.source->series == "5" &&
                back.source->prerelease,
            "the recipe reads back: " + text);
    alfs::core::CustomRecipe plain;
    plain.id = "tool";
    plain.name = "tool";
    plain.menu_path = {"Custom", "Tools"};
    plain.commands = {"make", "make install"};
    const std::string plain_text = alfs::core::format_custom_recipe(plain, {});
    require(plain_text.find("name =") == std::string::npos &&
                plain_text.find(R"(menu_path = ["Custom", "Tools"])") != std::string::npos &&
                parse(plain_text).at(0).commands == plain.commands,
            "a recipe with commands: " + plain_text);
}

/// @brief Checks how project addresses become source tables.
/// @throws std::runtime_error If an address is misread.
void test_source_from_url()
{
    using alfs::core::CustomSourceType;
    struct Case
    {
        std::string url;
        CustomSourceType type;
        std::string id;
        std::string name;
        std::string where;
    };
    const std::vector<Case> cases = {
        {"https://github.com/qbittorrent/qBittorrent", CustomSourceType::GitHub, "qbittorrent",
         "qBittorrent", "qbittorrent/qBittorrent"},
        {"https://github.com/libsdl-org/SDL_image.git", CustomSourceType::GitHub, "sdl_image",
         "SDL_image", "libsdl-org/SDL_image"},
        {"http://github.com/arvidn/libtorrent/releases/tag/v2.0.10", CustomSourceType::GitHub,
         "libtorrent", "libtorrent", "arvidn/libtorrent"},
        {"git@github.com:OpenSC/pkcs11-helper.git", CustomSourceType::GitHub, "pkcs11-helper",
         "pkcs11-helper", "OpenSC/pkcs11-helper"},
        {"https://gitlab.com/libosinfo/osinfo-db-tools/-/tags", CustomSourceType::Git,
         "osinfo-db-tools", "osinfo-db-tools", "https://gitlab.com/libosinfo/osinfo-db-tools.git"},
        {"https://gitlab.freedesktop.org/xorg/lib/libx11", CustomSourceType::Git, "libx11",
         "libx11", "https://gitlab.freedesktop.org/xorg/lib/libx11.git"},
        {"https://codeberg.org/mbunkus/mkvtoolnix/releases", CustomSourceType::Git, "mkvtoolnix",
         "mkvtoolnix", "https://codeberg.org/mbunkus/mkvtoolnix.git"},
        {"https://sourceforge.net/projects/minidlna/files/minidlna/", CustomSourceType::SourceForge,
         "minidlna", "minidlna", "minidlna:minidlna"},
        {"https://sourceforge.net/projects/mad/", CustomSourceType::SourceForge, "mad", "mad",
         "mad:"},
        {"https://downloads.sourceforge.net/project/minidlna/minidlna/1.3.3/"
         "minidlna-1.3.3.tar.gz",
         CustomSourceType::SourceForge, "minidlna", "minidlna", "minidlna:minidlna"},
        {"https://thekelleys.org.uk/dnsmasq/", CustomSourceType::Html, "dnsmasq", "dnsmasq",
         "https://thekelleys.org.uk/dnsmasq/"},
        {"https://download.savannah.gnu.org/releases/dmidecode/dmidecode-3.6.tar.xz",
         CustomSourceType::Html, "dmidecode", "dmidecode",
         "https://download.savannah.gnu.org/releases/dmidecode/"},
        {"https://example.org/files/QMPlay2-src-24.06.16.tar.xz", CustomSourceType::Html,
         "qmplay2-src", "QMPlay2-src", "https://example.org/files/"},
        {"https://git.example.org/tools/hello.git", CustomSourceType::Git, "hello", "hello",
         "https://git.example.org/tools/hello.git"}};
    for (const Case &entry : cases)
    {
        const alfs::core::CustomSourceGuess guessed = alfs::core::custom_source_from_url(entry.url);
        const alfs::core::CustomSource &source = guessed.source;
        const std::string where = source.type == CustomSourceType::GitHub ? source.repo
                                  : source.type == CustomSourceType::SourceForge
                                      ? source.project + ":" + source.path
                                      : source.url;
        require(source.type == entry.type && guessed.id == entry.id && guessed.name == entry.name &&
                    where == entry.where,
                entry.url + " -> " + std::string(alfs::core::custom_source_type_name(source.type)) +
                    " " + where + ", id " + guessed.id + ", name " + guessed.name);
    }
    require(alfs::core::custom_source_from_url("https://example.org/").id.empty(),
            "a page without a path names no package");
    for (const std::string_view bad :
         {"ftp://example.org/x/", "github.com/a/b", "https://github.com/onlyowner", "",
          "https://example.org/a b/", "ssh://git@example.org/x.git"})
        require(
            !error_of([&] { static_cast<void>(alfs::core::custom_source_from_url(bad)); }).empty(),
            "refused: " + std::string(bad));
}
} // namespace

int main(int argc, char **argv)
{
    alfs::test::CaseRunner cases(argc, argv);
    cases.run("templates", test_templates);
    cases.run("build_system_names", test_build_system_names);
    cases.run("guess_order", test_guess_order);
    cases.run("make_prefix", test_make_prefix);
    cases.run("guess_notes", test_guess_notes);
    cases.run("recipe_build_keys", test_recipe_build_keys);
    cases.run("recipe_text_round_trip", test_recipe_text_round_trip);
    cases.run("source_from_url", test_source_from_url);
    return cases.finish();
}
