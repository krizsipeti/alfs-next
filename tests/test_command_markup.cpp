#include "alfs/parser/CommandMarkup.hpp"

#include <pugixml.hpp>

#include <cassert>
#include <iostream>
#include <string>
#include <vector>

namespace
{
using namespace alfs::parser::command_markup;

/// @brief Parses an XML fragment and returns its first `<userinput>` element.
/// @param document Document that owns the parsed nodes.
/// @param xml Fragment containing a `<screen><userinput>`.
/// @return The `<userinput>` element.
/// @throws None.
pugi::xml_node first_userinput(pugi::xml_document &document, const char *xml)
{
    const pugi::xml_parse_result parsed = document.load_string(xml);
    assert(parsed);
    return document.select_node("//userinput").node();
}

/// @brief Checks which configuration commands need a booted system.
/// @throws None.
void test_running_system_commands()
{
    assert(needs_running_system("systemctl start sshd"));
    assert(needs_running_system("systemctl --user restart pipewire"));
    assert(!needs_running_system("systemctl enable sshd"));
    assert(needs_running_system("/etc/rc.d/init.d/postgresql start"));
    assert(needs_running_system("su - postgres -c '/usr/bin/createdb test'"));
    assert(needs_running_system("su - postgres -c '/usr/bin/postgres -D /srv/pgsql/data'"));
    // A database directory named after the server is not a client call.
    assert(!needs_running_system(
        "mariadb-install-db --basedir=/usr --datadir=/srv/mariadb --user=mariadb"));
    assert(needs_running_system("DISPLAY=:0 xrandr --output HDMI-1 --auto"));
    assert(needs_running_system("/usr/sbin/krb5kdc"));
    assert(needs_running_system("dbus-daemon --session &"));
    assert(!needs_running_system("make && make install"));
    // Text inside a here-document is file content, not a command.
    assert(!needs_running_system("cat > /etc/demo.conf << \"EOF\"\nsystemctl start demo\nEOF"));
}

/// @brief Checks the home-directory and boot-script detectors.
/// @throws None.
void test_home_and_unit_commands()
{
    assert(writes_user_home("cat > ~/.xinitrc << \"EOF\"\nexec startx\nEOF"));
    assert(writes_user_home("install -m644 demo.conf $HOME/.config/demo.conf"));
    assert(!writes_user_home("cat > /etc/skel/.bashrc << \"EOF\"\ncd ~/\nEOF"));
    assert(!writes_user_home("sed -i 's/~$//' /etc/demo.conf"));
    // Here-documents end at delimiters with punctuation; a quoted or
    // arithmetic `<<` opens none, so the lines after it are still seen.
    assert(writes_user_home("cat > /etc/a << 'EOF-1'\ncd ~/\nEOF-1\nls ~/"));
    assert(!writes_user_home("cat > /etc/a << 'EOF-1'\nls ~/\nEOF-1"));
    assert(writes_user_home("echo \"a << b\"\nls ~/"));
    assert(writes_user_home("x=$(( 1 << 2 ))\nls ~/"));
    assert(!writes_user_home("cat <<-EOF\n\tls ~/\n\tEOF\necho done"));
    assert(installs_init_unit("make install-sshd"));
    assert(!installs_init_unit("make install"));
}

/// @brief Checks screen skipping and role mapping from DocBook markup.
/// @throws None.
void test_screen_markup()
{
    pugi::xml_document document;
    assert(skips_screen(
        first_userinput(document, "<screen role='nodump'><userinput>ls</userinput></screen>")));
    assert(skips_screen(
        first_userinput(document, "<screen remap='nodump'><userinput>ls</userinput></screen>")));
    assert(skips_screen(
        first_userinput(document, "<screen remap='doc'><userinput>make doc</userinput></screen>")));
    assert(!skips_screen(
        first_userinput(document, "<screen role='root'><userinput>make</userinput></screen>")));

    using alfs::core::CommandRole;
    assert(screen_command_role(first_userinput(
               document, "<screen remap='test'><userinput>make check</userinput></screen>")) ==
           CommandRole::Test);
    assert(screen_command_role(first_userinput(
               document, "<screen><userinput remap='install'>make install</userinput></screen>")) ==
           CommandRole::Install);
    assert(screen_command_role(first_userinput(
               document, "<screen><userinput>make</userinput></screen>")) == CommandRole::Build);
}

/// @brief Checks placeholder expansion and the placeholders left to the user.
/// @throws None.
void test_placeholders()
{
    const PlaceholderValues values{.paper_size = "letter", .locale = "hu_HU.UTF-8@euro"};
    assert(expand_replaceable_placeholder("<paper_size>", values) == "letter");
    assert(expand_replaceable_placeholder("<ll>", values) == "hu");
    assert(expand_replaceable_placeholder("<CC>", values) == "HU");
    assert(expand_replaceable_placeholder("<N>", values) == "4");

    pugi::xml_document document;
    const pugi::xml_node usermod = first_userinput(
        document, "<screen><userinput>usermod -a -G lpadmin "
                  "<replaceable>&lt;username&gt;</replaceable></userinput></screen>");
    assert(unresolved_placeholders(usermod, "systemd", values, false) ==
           std::vector<std::string>{"<username>"});

    const pugi::xml_node interface =
        first_userinput(document, "<screen><userinput>systemctl enable wpa_supplicant@"
                                  "<replaceable>wlan0</replaceable></userinput></screen>");
    // An unbracketed default is the reader's choice only in configuration.
    assert(unresolved_placeholders(interface, "systemd", values, false).empty());
    assert(unresolved_placeholders(interface, "systemd", values, true) ==
           std::vector<std::string>{"<wlan0>"});

    // A password is listed for the menu but never leaves its command out: it
    // defaults to alfs-default, and [replaceables] can set another one.
    const pugi::xml_node password = first_userinput(
        document, "<screen><userinput>mysqladmin -u root password "
                  "<replaceable>&lt;new-password&gt;</replaceable></userinput></screen>");
    assert(user_placeholders(password, "systemd", values, false) ==
           std::vector<std::string>{"<new-password>"});
    assert(unresolved_placeholders(password, "systemd", values, false).empty());
    assert(expand_replaceable_placeholder("<new-password>", values) == "alfs-default");
    PlaceholderValues custom = values;
    custom.replaceables = {{"<new-password>", "s3cret"}};
    assert(expand_replaceable_placeholder("<new-password>", custom) == "s3cret");
}

/// @brief Checks that user values fill placeholders and leave only unknown ones.
/// @throws None.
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
    assert(expand_replaceable_placeholder("<username>", values) == "pkr");
    assert(expand_replaceable_placeholder("username", values) == "pkr");
    // An unbracketed default the user configured is replaced as well.
    assert(expand_replaceable_placeholder("wlan0", values) == "wlp2s0");
    // Quotes around a placeholder stay around its value.
    assert(expand_replaceable_placeholder("\"<your keyboard comma separated list>\"", values) ==
           "\"hu,us\"");
    // A user value wins over the built-in one.
    assert(expand_replaceable_placeholder("<N>", values) == "8");
    assert(expand_replaceable_placeholder("<empty>", values) == "empty");

    pugi::xml_document document;
    const pugi::xml_node twice = first_userinput(
        document, "<screen><userinput>usermod -a -G kvm <replaceable>&lt;username&gt;</replaceable>"
                  " &amp;&amp; chown <replaceable>&lt;username&gt;</replaceable> "
                  "<replaceable>&lt;empty&gt;</replaceable> "
                  "<replaceable>&lt;paper_size&gt;</replaceable></userinput></screen>");
    // Built-in values are not the user's; each placeholder is listed once.
    assert((user_placeholders(twice, "systemd", values, false) ==
            std::vector<std::string>{"<username>", "<empty>"}));
    // An empty user value is no value.
    assert(unresolved_placeholders(twice, "systemd", values, false) ==
           std::vector<std::string>{"<empty>"});

    const pugi::xml_node interface =
        first_userinput(document, "<screen><userinput>systemctl enable wpa_supplicant@"
                                  "<replaceable>wlan0</replaceable></userinput></screen>");
    assert(user_placeholders(interface, "systemd", values, true) ==
           std::vector<std::string>{"<wlan0>"});
    assert(unresolved_placeholders(interface, "systemd", values, true).empty());

    const pugi::xml_node keyboard = first_userinput(
        document, "<screen><userinput>echo 'setxkbmap <replaceable>\"&lt;your keyboard comma "
                  "separated list&gt;\"</replaceable>'</userinput></screen>");
    assert(user_placeholders(keyboard, "systemd", {}, false) ==
           std::vector<std::string>{"<your keyboard comma separated list>"});
    assert(unresolved_placeholders(keyboard, "systemd", values, false).empty());
}

/// @brief Checks the detector of commands that read a password from the terminal.
/// @throws None.
void test_password_prompts()
{
    assert(prompts_for_password("kdb5_util create -r EXAMPLE.HU -s"));
    assert(prompts_for_password("/usr/sbin/kdb5_util stash"));
    assert(!prompts_for_password("kdb5_util create -r EXAMPLE.HU -s -P secret"));
    assert(!prompts_for_password("kdb5_util dump /tmp/dump"));
    assert(!prompts_for_password("cat > /tmp/x << \"EOF\"\nkdb5_util create -s\nEOF"));
}
} // namespace

int main()
{
    test_running_system_commands();
    test_home_and_unit_commands();
    test_screen_markup();
    test_placeholders();
    test_user_values();
    test_password_prompts();
    std::cout << "All command markup tests passed!\n";
    return 0;
}
