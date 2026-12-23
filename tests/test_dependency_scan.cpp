#include "alfs/core/BookSource.hpp"
#include "alfs/core/DependencyMatch.hpp"
#include "alfs/core/DependencyScan.hpp"
#include "alfs/core/PackageNode.hpp"
#include "alfs/core/SourceArtifact.hpp"

#include <algorithm>
#include <filesystem>
#include <functional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include "TestSupport.hpp"

namespace
{
using alfs::core::DeclaredDependency;
using alfs::core::DependencyKind;
using alfs::test::require;

/// @brief Writes declarations as one line each, for comparisons.
/// @param declared Declarations.
/// @return `kind:name version [optional]` lines.
/// @throws std::bad_alloc If memory runs out.
std::string describe(const std::vector<DeclaredDependency> &declared)
{
    std::string text;
    for (const DeclaredDependency &dependency : declared)
    {
        text += std::string(alfs::core::dependency_kind_name(dependency.kind));
        text += ':';
        text += dependency.name;
        if (!dependency.version.empty())
        {
            text += ' ';
            text += dependency.version;
        }
        if (!dependency.required)
            text += " [optional]";
        text += '\n';
    }
    return text;
}

/// @brief Checks which files of a tree are read.
/// @throws std::runtime_error If a file is picked or skipped wrongly.
void test_dependency_files()
{
    for (const std::string_view path :
         {"meson.build", "CMakeLists.txt", "configure.ac", "configure.in", "pyproject.toml",
          "src/meson.build", "lib/CMakeLists.txt"})
        require(alfs::core::is_dependency_file(path), std::string(path) + " is read");
    for (const std::string_view path :
         {"subprojects/zlib/meson.build", "third_party/CMakeLists.txt", "vendor/meson.build",
          "a/b/meson.build", "Makefile", "setup.py", "meson_options.txt", ""})
        require(!alfs::core::is_dependency_file(path), std::string(path) + " is not read");
}

/// @brief Checks the Meson reader.
/// @throws std::runtime_error If a declaration is missed or misread.
void test_meson()
{
    const std::string text = R"text(project('demo', 'c', version: '1.0')
# dependency('commented')
glib = dependency('glib-2.0', version: '>= 2.70')
gio = dependency('gio-2.0',
  version : ['>=2.70', '<3'],
  required: true)
x11 = dependency('x11', required: get_option('x11'))
opt = dependency('libnotify', required : false)
name = 'zlib'
z = dependency(name)
m = cc.find_library('m', required: false)
sassc = find_program('sassc')
s = 'dependency(\'in-a-string\')'
t = '''dependency('in-a-long-string')'''
)text";
    require(describe(alfs::core::scan_build_file("meson.build", text)) ==
                "pkg-config:glib-2.0 >= 2.70\n"
                "pkg-config:gio-2.0 >=2.70, <3\n"
                "pkg-config:x11 [optional]\n"
                "pkg-config:libnotify [optional]\n"
                "library:m [optional]\n"
                "program:sassc\n",
            "meson declarations: " + describe(alfs::core::scan_build_file("meson.build", text)));
    const std::vector<DeclaredDependency> tests =
        alfs::core::scan_build_file("tests/meson.build", "dependency('check')\n");
    require(tests.size() == 1 && !tests.front().required &&
                tests.front().file == "tests/meson.build",
            "a test directory's dependencies are optional");
}

/// @brief Checks the CMake reader.
/// @throws std::runtime_error If a declaration is missed or misread.
void test_cmake()
{
    const std::string text = R"text(cmake_minimum_required(VERSION 3.16)
project(demo)
# find_package(Commented REQUIRED)
#[[ find_package(Bracketed REQUIRED) ]]
find_package(Qt6 6.5 REQUIRED COMPONENTS Core Widgets)
find_package(ZLIB REQUIRED)
find_package(Doxygen)
find_package(${VAR} REQUIRED)
pkg_check_modules(GLIB REQUIRED IMPORTED_TARGET glib-2.0>=2.70 gio-2.0)
pkg_search_module(SSL openssl libssl)
find_library(MATH_LIB NAMES m libm)
find_program(GIT_EXE git)
message("find_package(InString REQUIRED)")
)text";
    require(describe(alfs::core::scan_build_file("CMakeLists.txt", text)) ==
                "cmake:Qt6 6.5\n"
                "cmake:ZLIB\n"
                "cmake:Doxygen [optional]\n"
                "pkg-config:glib-2.0 >=2.70\n"
                "pkg-config:gio-2.0\n"
                "pkg-config:openssl [optional]\n"
                "library:m [optional]\n"
                "program:git [optional]\n",
            "cmake declarations: " + describe(alfs::core::scan_build_file("CMakeLists.txt", text)));
}

/// @brief Checks the Autoconf reader.
/// @throws std::runtime_error If a declaration is missed or misread.
void test_autoconf()
{
    const std::string text = R"text(AC_INIT([demo], [1.0])
dnl PKG_CHECK_MODULES([X], [commented])
# PKG_CHECK_MODULES([Y], [commented-too])
PKG_CHECK_MODULES([GTK], [gtk+-3.0 >= 3.24 glib-2.0])
PKG_CHECK_MODULES([NOTIFY], [libnotify], [have_notify=yes], [have_notify=no])
PKG_CHECK_MODULES([CURL], [libcurl], [], [AC_MSG_ERROR([libcurl is needed])])
AS_IF([test x$enable_x = xyes], [PKG_CHECK_MODULES([X11], [x11])])
PKG_CHECK_EXISTS([wayland-client], [have_wayland=yes])
AC_CHECK_LIB([z], [inflate], [], [AC_MSG_ERROR([zlib])])
AC_CHECK_LIB([m], [sqrt])
AC_PATH_PROG([XSLTPROC], [xsltproc])
)text";
    require(describe(alfs::core::scan_build_file("configure.ac", text)) ==
                "pkg-config:gtk+-3.0 >= 3.24\n"
                "pkg-config:glib-2.0\n"
                "pkg-config:libnotify [optional]\n"
                "pkg-config:libcurl\n"
                "pkg-config:x11\n"
                "pkg-config:wayland-client [optional]\n"
                "library:z\n"
                "library:m [optional]\n"
                "program:xsltproc [optional]\n",
            "autoconf declarations: " +
                describe(alfs::core::scan_build_file("configure.ac", text)));
}

/// @brief Checks the pyproject.toml reader.
/// @throws std::runtime_error If a requirement is missed or misread.
void test_pyproject()
{
    const std::string text = R"text([build-system]
requires = ["setuptools>=61", "wheel"]
[project]
name = "demo"
dependencies = ["requests >= 2.0", "tomli; python_version < '3.11'", "PyYAML[extra]==6.*"]
)text";
    require(
        describe(alfs::core::scan_build_file("pyproject.toml", text)) == "python:setuptools >=61\n"
                                                                         "python:wheel\n"
                                                                         "python:requests >= 2.0\n"
                                                                         "python:tomli [optional]\n"
                                                                         "python:PyYAML ==6.*\n",
        "pyproject requirements: " + describe(alfs::core::scan_build_file("pyproject.toml", text)));
    require(alfs::core::scan_build_file("pyproject.toml", "not [valid toml").empty(),
            "an invalid file declares nothing");
}

/// @brief Checks merging and the lock keys.
/// @throws std::runtime_error If declarations merge wrongly.
void test_merge()
{
    const std::vector<DeclaredDependency> declared = {{.kind = DependencyKind::PkgConfig,
                                                       .name = "glib-2.0",
                                                       .version = ">= 2.70",
                                                       .required = false,
                                                       .file = "meson.build"},
                                                      {.kind = DependencyKind::Python,
                                                       .name = "flit_core",
                                                       .version = "",
                                                       .required = true,
                                                       .file = "pyproject.toml"},
                                                      {.kind = DependencyKind::PkgConfig,
                                                       .name = "GLib-2.0",
                                                       .version = "",
                                                       .required = true,
                                                       .file = "src/meson.build"},
                                                      {.kind = DependencyKind::Python,
                                                       .name = "flit-core",
                                                       .version = "",
                                                       .required = false,
                                                       .file = "pyproject.toml"},
                                                      {.kind = DependencyKind::CMake,
                                                       .name = "glib-2.0",
                                                       .version = "",
                                                       .required = false,
                                                       .file = "CMakeLists.txt"}};
    const std::vector<DeclaredDependency> merged =
        alfs::core::merge_declared_dependencies(declared);
    require(describe(merged) == "pkg-config:glib-2.0 >= 2.70\npython:flit_core\n"
                                "cmake:glib-2.0 [optional]\n",
            "merged by kind and normal name: " + describe(merged));
    require(merged.front().file == "meson.build", "the first declaration keeps its file");
    require(alfs::core::declared_dependency_key(merged.at(1)) == "python:flit-core",
            "the lock key uses the normal name");
}

/// @brief Makes a buildable package node.
/// @param node_id Node ID such as `blfs:glib2`.
/// @param name Package name with its version.
/// @param book Book of the node.
/// @param archive Source archive name, or empty.
/// @return The node.
/// @throws std::bad_alloc If memory runs out.
alfs::core::PackageNode package(const std::string &node_id, const std::string &name,
                                alfs::core::BookSource book, const std::string &archive = {})
{
    alfs::core::PackageNode node;
    node.node_id = node_id;
    node.xml_id = node_id.substr(node_id.find(':') + 1);
    node.name = name;
    node.book = book;
    node.buildable = true;
    if (!archive.empty())
    {
        alfs::core::SourceArtifact artifact;
        artifact.filename = archive;
        artifact.url = "https://example.org/" + archive;
        node.artifacts.push_back(artifact);
    }
    return node;
}

/// @brief Checks the rules file format and the shipped rules.
/// @throws std::runtime_error If rules are misread or invalid ones accepted.
void test_name_rules()
{
    const alfs::core::DependencyNameRules rules = alfs::core::DependencyNameRules::parse(
        "[pkg-config]\n\"gio-2.0\" = \"glib2\"\n[cmake]\nThreads = \"\"\n", "test");
    require(rules.size() == 2 && rules.lookup(DependencyKind::PkgConfig, "GIO_2.0") == "glib2" &&
                rules.lookup(DependencyKind::CMake, "threads") == std::string() &&
                !rules.lookup(DependencyKind::Library, "threads"),
            "rules by kind and normal name");
    for (const std::string_view text : {"[unknown]\na = \"b\"\n", "[cmake]\na = 1\n", "x = ["})
    {
        bool refused = false;
        try
        {
            static_cast<void>(alfs::core::DependencyNameRules::parse(text, "bad"));
        }
        catch (const std::runtime_error &)
        {
            refused = true;
        }
        require(refused, "invalid rules are refused: " + std::string(text));
    }
    const alfs::core::DependencyNameRules shipped = alfs::core::DependencyNameRules::load(
        std::filesystem::path(ALFS_SOURCE_DIR) / "rules" / "dependency_names.toml");
    require(shipped.size() > 100 &&
                shipped.lookup(DependencyKind::PkgConfig, "gobject-2.0") == "glib2",
            "the shipped rules load");
}

/// @brief Checks how declared names find their packages.
/// @throws std::runtime_error If a name is matched wrongly.
void test_matching()
{
    using alfs::core::BookSource;
    alfs::core::PackageNode xorg =
        package("blfs:xorg7-lib", "Xorg Libraries", BookSource::BLFS, "libXext-1.3.6.tar.xz");
    xorg.artifacts.push_back(
        package("x:y", "y", BookSource::BLFS, "libX11-1.8.12.tar.xz").artifacts.front());
    alfs::core::PackageNode intro = package("blfs:introduction", "Introduction", BookSource::BLFS);
    intro.buildable = false;
    const std::vector<alfs::core::PackageNode> packages = {
        package("lfs:ch-system-zlib", "Zlib-1.3.1", BookSource::LFS, "zlib-1.3.1.tar.gz"),
        package("blfs:glib2", "GLib-2.84.4", BookSource::BLFS, "glib-2.84.4.tar.xz"),
        package("glfs:glib2", "GLib-2.84.4", BookSource::GLFS, "glib-2.84.4.tar.xz"),
        package("blfs:gtk3", "GTK-3.24.50", BookSource::BLFS, "gtk-3.24.50.tar.xz"),
        package("blfs:curl", "cURL-8.15.0", BookSource::BLFS, "curl-8.15.0.tar.xz"),
        package("blfs:libxml2", "libxml2-2.14.5", BookSource::BLFS, "libxml2-2.14.5.tar.xz"),
        package("custom:qbittorrent", "qBittorrent", BookSource::Custom),
        package("custom:introduction-tool", "introduction", BookSource::Custom),
        xorg,
        intro};
    const alfs::core::DependencyNameRules rules = alfs::core::DependencyNameRules::parse(
        "[pkg-config]\n\"gio-2.0\" = \"glib2\"\n\"threads\" = \"\"\n\"libfoo\" = \"foo\"\n",
        "rules");
    const auto declared = [](DependencyKind kind, const std::string &name)
    {
        return DeclaredDependency{
            .kind = kind, .name = name, .version = {}, .required = true, .file = "meson.build"};
    };
    const std::vector<DeclaredDependency> names = {
        declared(DependencyKind::PkgConfig, "zlib"),
        declared(DependencyKind::PkgConfig, "glib-2.0"),
        declared(DependencyKind::PkgConfig, "gio-2.0"),
        declared(DependencyKind::PkgConfig, "gtk+-3.0"),
        declared(DependencyKind::PkgConfig, "libcurl"),
        declared(DependencyKind::PkgConfig, "libxml-2.0"),
        declared(DependencyKind::PkgConfig, "x11"),
        declared(DependencyKind::PkgConfig, "threads"),
        declared(DependencyKind::PkgConfig, "libfoo"),
        declared(DependencyKind::PkgConfig, "nothing-like-it"),
        declared(DependencyKind::PkgConfig, "introduction"),
        declared(DependencyKind::CMake, "qBittorrent"),
        declared(DependencyKind::PkgConfig, "self")};
    std::vector<alfs::core::PackageNode> with_self = packages;
    with_self.push_back(package("custom:self", "self-1.0", BookSource::Custom));
    const std::vector<alfs::core::DependencyMatch> matches =
        alfs::core::match_declared_dependencies(names, with_self, rules, "custom:self");
    std::string text;
    for (const alfs::core::DependencyMatch &match : matches)
        text += match.declared.name + "=" + (match.base_system ? "base" : match.node_id) + "\n";
    require(text == "zlib=base\nglib-2.0=blfs:glib2\ngio-2.0=blfs:glib2\ngtk+-3.0=blfs:gtk3\n"
                    "libcurl=blfs:curl\nlibxml-2.0=blfs:libxml2\nx11=blfs:xorg7-lib\n"
                    "threads=base\nlibfoo=\nnothing-like-it=\n"
                    "introduction=custom:introduction-tool\nqBittorrent=custom:qbittorrent\n"
                    "self=\n",
            "matches: " + text);
}
} // namespace

/// @brief Runs the dependency scanner and matcher tests.
/// @param argc Argument count.
/// @param argv Case filters and `--list` (see alfs::test::CaseRunner).
/// @return Zero when every selected case passes, one when a case fails.
int main(int argc, char **argv)
{
    alfs::test::CaseRunner cases(argc, argv);
    cases.run("dependency_files", test_dependency_files);
    cases.run("meson", test_meson);
    cases.run("cmake", test_cmake);
    cases.run("autoconf", test_autoconf);
    cases.run("pyproject", test_pyproject);
    cases.run("merge", test_merge);
    cases.run("name_rules", test_name_rules);
    cases.run("matching", test_matching);
    return cases.finish();
}
