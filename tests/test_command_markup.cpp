#include "alfs/parser/CommandMarkup.hpp"

#include <pugixml.hpp>

#include <iostream>
#include <string>
#include <vector>

#include "TestSupport.hpp"

namespace
{
using alfs::test::require;

using namespace alfs::parser::command_markup;

/// @brief Parses an XML fragment and returns its first `<userinput>` element.
/// @param document Document that owns the parsed nodes.
/// @param xml Fragment containing a `<screen><userinput>`.
/// @return The `<userinput>` element.
/// @throws std::runtime_error If a check fails.
pugi::xml_node first_userinput(pugi::xml_document &document, const char *xml)
{
    const pugi::xml_parse_result parsed = document.load_string(xml);
    require(parsed, "the XML fragment parses");
    return document.select_node("//userinput").node();
}

/// @brief Checks which configuration commands need a booted system.
/// @throws std::runtime_error If a check fails.
void test_running_system_commands()
{
    require(needs_running_system("systemctl start sshd"),
            "starting a service needs a running system");
    require(needs_running_system("systemctl --user restart pipewire"),
            "restarting a user service needs a running system");
    require(!needs_running_system("systemctl enable sshd"),
            "enabling a service does not need a running system");
    require(needs_running_system("/etc/rc.d/init.d/postgresql start"),
            "a SysV start script call needs a running system");
    require(needs_running_system("su - postgres -c '/usr/bin/createdb test'"),
            "a database client call needs a running system");
    require(needs_running_system("su - postgres -c '/usr/bin/postgres -D /srv/pgsql/data'"),
            "starting a database server needs a running system");
    // A database directory named after the server is not a client call.
    require(!needs_running_system(
                "mariadb-install-db --basedir=/usr --datadir=/srv/mariadb --user=mariadb"),
            "a database directory named after the server is no client call");
    require(needs_running_system("DISPLAY=:0 xrandr --output HDMI-1 --auto"),
            "an X client call needs a running system");
    require(needs_running_system("/usr/sbin/krb5kdc"),
            "starting a server daemon needs a running system");
    require(needs_running_system("dbus-daemon --session &"),
            "starting a session bus needs a running system");
    require(!needs_running_system("make && make install"),
            "building and installing does not need a running system");
    // Text inside a here-document is file content, not a command.
    require(!needs_running_system("cat > /etc/demo.conf << \"EOF\"\nsystemctl start demo\nEOF"),
            "a command in a here-document body is file content");
}

/// @brief Checks the home-directory and boot-script detectors.
/// @throws std::runtime_error If a check fails.
void test_home_and_unit_commands()
{
    require(writes_user_home("cat > ~/.xinitrc << \"EOF\"\nexec startx\nEOF"),
            "writing ~/.xinitrc writes the user's home");
    require(writes_user_home("install -m644 demo.conf $HOME/.config/demo.conf"),
            "installing into $HOME writes the user's home");
    require(!writes_user_home("cat > /etc/skel/.bashrc << \"EOF\"\ncd ~/\nEOF"),
            "a ~ inside a here-document for /etc/skel is file content");
    require(!writes_user_home("sed -i 's/~$//' /etc/demo.conf"),
            "a ~ in a sed expression is no home directory");
    // Here-documents end at delimiters with punctuation; a quoted or
    // arithmetic `<<` opens none, so the lines after it are still seen.
    require(writes_user_home("cat > /etc/a << 'EOF-1'\ncd ~/\nEOF-1\nls ~/"),
            "a ~ after a here-document with a punctuated delimiter is seen");
    require(!writes_user_home("cat > /etc/a << 'EOF-1'\nls ~/\nEOF-1"),
            "a ~ inside a here-document with a punctuated delimiter is file content");
    require(writes_user_home("echo \"a << b\"\nls ~/"), "a quoted << opens no here-document");
    require(writes_user_home("x=$(( 1 << 2 ))\nls ~/"), "an arithmetic << opens no here-document");
    require(!writes_user_home("cat <<-EOF\n\tls ~/\n\tEOF\necho done"),
            "a ~ inside a <<- here-document is file content");
    require(installs_init_unit("make install-sshd"), "make install-<unit> installs a boot script");
    require(!installs_init_unit("make install"), "make install installs no boot script");
}

/// @brief Checks screen skipping and role mapping from DocBook markup.
/// @throws std::runtime_error If a check fails.
void test_screen_markup()
{
    pugi::xml_document document;
    require(skips_screen(first_userinput(
                document, "<screen role='nodump'><userinput>ls</userinput></screen>")),
            "role nodump skips the screen");
    require(skips_screen(first_userinput(
                document, "<screen remap='nodump'><userinput>ls</userinput></screen>")),
            "remap nodump skips the screen");
    require(skips_screen(first_userinput(
                document, "<screen remap='doc'><userinput>make doc</userinput></screen>")),
            "remap doc skips the screen");
    require(!skips_screen(first_userinput(
                document, "<screen role='root'><userinput>make</userinput></screen>")),
            "role root keeps the screen");

    using alfs::core::CommandRole;
    require(screen_command_role(first_userinput(
                document, "<screen remap='test'><userinput>make check</userinput></screen>")) ==
                CommandRole::Test,
            "remap test makes test commands");
    require(
        screen_command_role(first_userinput(
            document, "<screen><userinput remap='install'>make install</userinput></screen>")) ==
            CommandRole::Install,
        "remap install on the userinput makes install commands");
    require(screen_command_role(first_userinput(
                document, "<screen><userinput>make</userinput></screen>")) == CommandRole::Build,
            "a plain screen makes build commands");
}

/// @brief Checks placeholder expansion and the placeholders left to the user.
/// @throws std::runtime_error If a check fails.
void test_placeholders()
{
    const PlaceholderValues values{.paper_size = "letter", .locale = "hu_HU.UTF-8@euro"};
    require(expand_replaceable_placeholder("<paper_size>", values) == "letter",
            "<paper_size> expands to the configured paper size");
    require(expand_replaceable_placeholder("<ll>", values) == "hu",
            "<ll> expands to the locale's language");
    require(expand_replaceable_placeholder("<CC>", values) == "HU",
            "<CC> expands to the locale's country");
    require(expand_replaceable_placeholder("<N>", values) == "4", "<N> expands to a job count");

    pugi::xml_document document;
    const pugi::xml_node usermod = first_userinput(
        document, "<screen><userinput>usermod -a -G lpadmin "
                  "<replaceable>&lt;username&gt;</replaceable></userinput></screen>");
    require(unresolved_placeholders(usermod, "systemd", values, false) ==
                std::vector<std::string>{"<username>"},
            "an unset <username> is left to the user");

    const pugi::xml_node interface =
        first_userinput(document, "<screen><userinput>systemctl enable wpa_supplicant@"
                                  "<replaceable>wlan0</replaceable></userinput></screen>");
    // An unbracketed default is the reader's choice only in configuration.
    require(unresolved_placeholders(interface, "systemd", values, false).empty(),
            "an unbracketed default is the reader's choice only in configuration");
    require(unresolved_placeholders(interface, "systemd", values, true) ==
                std::vector<std::string>{"<wlan0>"},
            "an unbracketed default in configuration is left to the user");

    // A password is listed for the menu but never leaves its command out: it
    // defaults to alfs-default, and [replaceables] can set another one.
    const pugi::xml_node password = first_userinput(
        document, "<screen><userinput>mysqladmin -u root password "
                  "<replaceable>&lt;new-password&gt;</replaceable></userinput></screen>");
    require(user_placeholders(password, "systemd", values, false) ==
                std::vector<std::string>{"<new-password>"},
            "a password placeholder is listed as the user's");
    require(unresolved_placeholders(password, "systemd", values, false).empty(),
            "a password placeholder is never unresolved");
    require(expand_replaceable_placeholder("<new-password>", values) == "alfs-default",
            "a password placeholder defaults to alfs-default");
    PlaceholderValues custom = values;
    custom.replaceables = {{"<new-password>", "s3cret"}};
    require(expand_replaceable_placeholder("<new-password>", custom) == "s3cret",
            "a password set in [replaceables] wins over alfs-default");
}

/// @brief Checks that user values fill placeholders and leave only unknown ones.
/// @throws std::runtime_error If a check fails.
void test_user_values()
{
    const PlaceholderValues values{
        .paper_size = "A4",
        .locale = "C.UTF-8",
        .replaceables = {{"<username>", "pkr"},
                         {"<wlan0>", "wlp2s0"},
                         {"<your keyboard comma separated list>", "hu,us"},
                         {"<N>", "8"},
                         {"<empty>", ""}}};
    require(expand_replaceable_placeholder("<username>", values) == "pkr",
            "a user value fills its placeholder");
    require(expand_replaceable_placeholder("username", values) == "pkr",
            "a user value fills the unbracketed name too");
    // An unbracketed default the user configured is replaced as well.
    require(expand_replaceable_placeholder("wlan0", values) == "wlp2s0",
            "a configured unbracketed default is replaced as well");
    // Quotes around a placeholder stay around its value.
    require(expand_replaceable_placeholder("\"<your keyboard comma separated list>\"", values) ==
                "\"hu,us\"",
            "quotes around a placeholder stay around its value");
    // A user value wins over the built-in one.
    require(expand_replaceable_placeholder("<N>", values) == "8",
            "a user value wins over the built-in one");
    require(expand_replaceable_placeholder("<empty>", values) == "empty",
            "an empty user value leaves the placeholder's bare name");

    pugi::xml_document document;
    const pugi::xml_node twice = first_userinput(
        document, "<screen><userinput>usermod -a -G kvm <replaceable>&lt;username&gt;</replaceable>"
                  " &amp;&amp; chown <replaceable>&lt;username&gt;</replaceable> "
                  "<replaceable>&lt;empty&gt;</replaceable> "
                  "<replaceable>&lt;paper_size&gt;</replaceable></userinput></screen>");
    // Built-in values are not the user's; each placeholder is listed once.
    require(user_placeholders(twice, "systemd", values, false) ==
                std::vector<std::string>{"<username>", "<empty>"},
            "built-in values are not the user's and each placeholder is listed once");
    // An empty user value is no value.
    require(unresolved_placeholders(twice, "systemd", values, false) ==
                std::vector<std::string>{"<empty>"},
            "an empty user value is no value");

    const pugi::xml_node interface =
        first_userinput(document, "<screen><userinput>systemctl enable wpa_supplicant@"
                                  "<replaceable>wlan0</replaceable></userinput></screen>");
    require(user_placeholders(interface, "systemd", values, true) ==
                std::vector<std::string>{"<wlan0>"},
            "a configured unbracketed default is the user's in configuration");
    require(unresolved_placeholders(interface, "systemd", values, true).empty(),
            "a configured unbracketed default is resolved");

    const pugi::xml_node keyboard = first_userinput(
        document, "<screen><userinput>echo 'setxkbmap <replaceable>\"&lt;your keyboard comma "
                  "separated list&gt;\"</replaceable>'</userinput></screen>");
    require(user_placeholders(keyboard, "systemd", {}, false) ==
                std::vector<std::string>{"<your keyboard comma separated list>"},
            "a quoted placeholder is listed without its quotes");
    require(unresolved_placeholders(keyboard, "systemd", values, false).empty(),
            "a quoted placeholder with a user value is resolved");
}

/// @brief Checks the detector of commands that read a password from the terminal.
/// @throws std::runtime_error If a check fails.
void test_password_prompts()
{
    require(prompts_for_password("kdb5_util create -r EXAMPLE.HU -s"),
            "kdb5_util create prompts for a password");
    require(prompts_for_password("/usr/sbin/kdb5_util stash"),
            "kdb5_util stash prompts for a password");
    require(!prompts_for_password("kdb5_util create -r EXAMPLE.HU -s -P secret"),
            "kdb5_util with -P does not prompt");
    require(!prompts_for_password("kdb5_util dump /tmp/dump"), "kdb5_util dump does not prompt");
    require(!prompts_for_password("cat > /tmp/x << \"EOF\"\nkdb5_util create -s\nEOF"),
            "a command in a here-document body does not prompt");
}

/// @brief Checks that an account removal becomes safe to run a second time and rootless.
///
/// @details The LFS Chapter 8 cleanup page runs `userdel -r tester`; a cascade
/// rebuild runs the page again after the account is gone, and in a rootless
/// build the home directory belongs to the build user, so only a forced
/// `userdel -r` removes it.
///
/// @throws std::runtime_error If a check fails.
void test_account_removal_guard()
{
    require(guard_account_removal("userdel -r tester") ==
                "if id -u tester >/dev/null 2>&1; then userdel --force -r tester; fi",
            "the book's tester removal runs only while the account exists, forced");
    require(guard_account_removal("  userdel tester \n") ==
                "if id -u tester >/dev/null 2>&1; then userdel tester; fi",
            "surrounding white space is dropped, and a removal that keeps the home is not "
            "forced");
    require(guard_account_removal("/usr/sbin/userdel --remove --force build_user.2") ==
                "if id -u build_user.2 >/dev/null 2>&1; then "
                "/usr/sbin/userdel --remove --force build_user.2; fi",
            "a removal by path with long flags is guarded and not forced twice");
    require(guard_account_removal("userdel --remove tester") ==
                "if id -u tester >/dev/null 2>&1; then userdel --force --remove tester; fi",
            "the long option that removes the home is forced too");
    for (const std::string command : {"userdel -rf tester", "userdel -f -r tester"})
        require(guard_account_removal(command) ==
                    "if id -u tester >/dev/null 2>&1; then " + command + "; fi",
                "a removal that is already forced is only guarded: " + command);
    require(guard_account_removal("userdel -Z tester") ==
                "if id -u tester >/dev/null 2>&1; then userdel -Z tester; fi",
            "another short option is not taken for -r");

    for (const std::string command :
         {"userdel", "userdel -r", "userdel -R /mnt/lfs tester", "userdel --root=/mnt tester",
          "userdel -r tester && echo removed", "userdel -r tester; userdel -r other",
          "userdel -r \"$USER\"", "userdel -r tester\nuserdel -r other", "userdel -r 1tester",
          "useradd -m tester", "groupdel dummy", "echo userdel -r tester",
          "userdel -r tester > /dev/null"})
        require(guard_account_removal(command) == command,
                "a command that is not a plain account removal is kept: " + command);
}

/// @brief Checks that a plain `cp -i` or `mv -i` overwrites without asking.
///
/// @details The kernel page installs the kernel with `cp -iv`; when the kernel
/// is rebuilt on a finished system, the question reads end of file, and `cp`
/// keeps the old kernel and fails.
///
/// @throws std::runtime_error If a check fails.
void test_overwrite_prompt()
{
    require(drop_overwrite_prompt("cp -iv arch/x86/boot/bzImage /boot/vmlinuz-7.3.8-lfs-sysv") ==
                "cp -v arch/x86/boot/bzImage /boot/vmlinuz-7.3.8-lfs-sysv",
            "the kernel page's copy no longer asks");
    require(drop_overwrite_prompt("  cp -i System.map /boot/System.map-7.3.8 \n") ==
                "cp System.map /boot/System.map-7.3.8",
            "a lone -i goes away with the surrounding white space");
    require(drop_overwrite_prompt("/usr/bin/mv -vi -f a b") == "/usr/bin/mv -v -f a b",
            "a move by path loses the i of its group, other options stay");
    require(drop_overwrite_prompt("cp -i -- -i b") == "cp -- -i b",
            "a word after -- is a file name");

    for (const std::string command :
         {"cp -v a b", "cp -iS.orig a b", "cp -it /boot a", "cp --interactive a b",
          "cp -iv a b && ls", "cp -iv \"$F\" /boot", "cp -iv a*.conf /etc", "cp -iv a b > log",
          "cp -iv a b\ncp -iv c d", "rm -i a b", "install -iv a b", "echo cp -iv a b"})
        require(drop_overwrite_prompt(command) == command,
                "a command that is not a plain asking copy is kept: " + command);
}
} // namespace

/// @brief Runs the command markup tests.
///
/// @param argc Argument count.
/// @param argv Case filters and `--list` (see alfs::test::CaseRunner).
/// @return Zero when every selected case passes, one when a case fails, kSkipExitCode
///         when the filter selects no case.
int main(int argc, char **argv)
{
    alfs::test::CaseRunner cases(argc, argv);
    cases.run("running_system_commands", test_running_system_commands);
    cases.run("home_and_unit_commands", test_home_and_unit_commands);
    cases.run("screen_markup", test_screen_markup);
    cases.run("placeholders", test_placeholders);
    cases.run("user_values", test_user_values);
    cases.run("password_prompts", test_password_prompts);
    cases.run("account_removal_guard", test_account_removal_guard);
    cases.run("overwrite_prompt", test_overwrite_prompt);
    return cases.finish();
}
