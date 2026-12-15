// Exercise the Linux file dialog seam on a private bus. No desktop, user bus
// or installed chooser is used. Emit replies before the method returns so a
// client which subscribes too late cannot accidentally pass.
#include "ui/file_dialog.h"

#include <gio/gio.h>

#include <chrono>
#include <cstdlib>
#include <future>
#include <iostream>
#include <stdexcept>
#include <string>

namespace {

constexpr char kService[] = "org.freedesktop.portal.Desktop";
constexpr char kObject[] = "/org/freedesktop/portal/desktop";
constexpr char kFilter[] = "CAD\0*.step+;*.stp\0All files\0*.*\0";
constexpr char kMethods[] = R"(
<node><interface name="org.freedesktop.portal.FileChooser">
  <method name="OpenFile">
    <arg type="s" direction="in"/><arg type="s" direction="in"/>
    <arg type="a{sv}" direction="in"/><arg type="o" direction="out"/>
  </method>
  <method name="SaveFile">
    <arg type="s" direction="in"/><arg type="s" direction="in"/>
    <arg type="a{sv}" direction="in"/><arg type="o" direction="out"/>
  </method>
</interface></node>)";

void require(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}

void respond(GDBusConnection* bus, const gchar* sender, const gchar*, const gchar*,
             const gchar* method, GVariant* params, GDBusMethodInvocation* call, gpointer data) {
    const int index = (*static_cast<int*>(data))++;
    const bool folder = index == 2;
    g_autoptr(GVariant) options = g_variant_get_child_value(params, 2);
    const char* token = nullptr;
    const char* name = nullptr;
    gboolean directory = false;
    g_variant_lookup(options, "directory", "b", &directory);
    g_autoptr(GVariant) start = g_variant_lookup_value(options, "current_folder", G_VARIANT_TYPE_BYTESTRING);
    g_autoptr(GVariant) filters = g_variant_lookup_value(options, "filters", G_VARIANT_TYPE("a(sa(us))"));
    bool valid = g_variant_lookup(options, "handle_token", "&s", &token) && *token &&
                 g_str_equal(method, index == 1 ? "SaveFile" : "OpenFile") &&
                 directory == folder && start &&
                 g_str_equal(g_variant_get_bytestring(start), index == 0 ? "/tmp" : "/tmp/work");
    if (index == 1)
        valid = valid && g_variant_lookup(options, "current_name", "&s", &name) &&
                g_str_equal(name, "pin.step+");
    if (!folder) {
        g_autoptr(GVariant) expected = g_variant_parse(G_VARIANT_TYPE("a(sa(us))"),
            "[('CAD', [(0, '*.step+'), (0, '*.stp')]), ('All files', [(0, '*')])]",
            nullptr, nullptr, nullptr);
        valid = valid && filters && expected && g_variant_equal(expected, filters);
    }
    if (!valid || index > 8) {
        g_dbus_method_invocation_return_dbus_error(call, "org.example.BadOptions", "unexpected options");
        return;
    }
    const std::string path = std::string("/org/freedesktop/portal/desktop/request/mock/") + token;
    if (index == 8) {
        // A backend that exits with the chooser open never sends Response.
        g_dbus_method_invocation_return_value(call, g_variant_new("(o)", path.c_str()));
        g_autoptr(GVariant) released = g_dbus_connection_call_sync(
            bus, "org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus",
            "ReleaseName", g_variant_new("(s)", kService), G_VARIANT_TYPE("(u)"),
            G_DBUS_CALL_FLAGS_NONE, 5000, nullptr, nullptr);
        return;
    }
    auto send = [&](const char* object, unsigned code, const char* uri) {
        GVariantBuilder results;
        g_variant_builder_init(&results, G_VARIANT_TYPE_VARDICT);
        g_variant_builder_add(&results, "{sv}", "uris", g_variant_new_strv(&uri, uri ? 1 : 0));
        g_dbus_connection_emit_signal(bus, sender, object, "org.freedesktop.portal.Request",
                                      "Response", g_variant_new("(ua{sv})", code, &results), nullptr);
    };
    send("/org/freedesktop/portal/desktop/request/other", 0, "file:///tmp/wrong");
    const char* uris[] = {"file:///tmp/work/Bearing%20%231.step+", "file:///tmp/work/pin",
                          "file:///tmp/work", nullptr, nullptr, "file://other-host/tmp/not-local",
                          "https://example.invalid/test.step+", nullptr};
    send(path.c_str(), index == 3 ? 1 : index == 4 ? 2 : 0, uris[index]);
    g_dbus_method_invocation_return_value(call, g_variant_new("(o)", path.c_str()));
}

void exercise() {
    require(ui::openFileDialog(kFilter) == "/tmp/work/Bearing #1.step+", "open URI decoding");
    require(ui::saveFileDialog(kFilter, "step+", "pin.step+") == "/tmp/work/pin.step+",
            "save suggestion and extension");
    require(ui::openFolderDialog() == "/tmp/work", "folder selection");
    for (int i = 0; i < 2; ++i)
        require(ui::openFileDialog(kFilter).empty() && ui::takeFileDialogError().empty(),
                "Cancel and Escape are dismissals");
    for (int i = 0; i < 3; ++i)
        require(ui::openFileDialog(kFilter).empty() && !ui::takeFileDialogError().empty(),
                "reject nonlocal or absent paths");
    require(ui::openFileDialog(kFilter).empty() && !ui::takeFileDialogError().empty(),
            "portal disappeared during request");
}

void run() {
    g_autoptr(GDBusConnection) bus = g_bus_get_sync(G_BUS_TYPE_SESSION, nullptr, nullptr);
    require(bus, "connect to private session bus");
    g_autoptr(GVariant) name = g_dbus_connection_call_sync(
        bus, "org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus", "RequestName",
        g_variant_new("(su)", kService, 4u), G_VARIANT_TYPE("(u)"), G_DBUS_CALL_FLAGS_NONE,
        5000, nullptr, nullptr);
    guint32 owner = 0;
    if (name) g_variant_get(name, "(u)", &owner);
    require(owner == 1, "own private portal name");
    g_autoptr(GDBusNodeInfo) node = g_dbus_node_info_new_for_xml(kMethods, nullptr);
    require(node, "parse mock portal interface");
    const GDBusInterfaceVTable methods{respond, nullptr, nullptr, {}};
    int count = 0;
    auto id = g_dbus_connection_register_object(bus, kObject, node->interfaces[0], &methods,
                                                 &count, nullptr, nullptr);
    require(id, "register private portal");
    auto client = std::async(std::launch::async, exercise);
    while (client.wait_for(std::chrono::milliseconds(1)) != std::future_status::ready)
        g_main_context_iteration(nullptr, false);
    g_dbus_connection_unregister_object(bus, id);
    client.get();
    require(count == 9, "every operation reached the portal");
}

}  // namespace

int main() {
    g_autoptr(GTestDBus) session = g_test_dbus_new(G_TEST_DBUS_NONE);
    g_test_dbus_up(session);
    setenv("PATH", "/no-helpers", 1);
    setenv("CHUDWARE_START_DIR", "/tmp", 1);
    try {
        run();
    } catch (const std::exception& error) {
        std::cerr << "FAILED: " << error.what() << '\n';
        return 1;
    }
    g_test_dbus_down(session);
    return 0;
}
