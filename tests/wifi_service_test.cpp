#include "greeter/glib_dispatch.h"
#include "greeter/wifi_service.h"

#include <chrono>
#include <cstdio>
#include <gio/gio.h>
#include <glib-unix.h>
#include <stdexcept>
#include <unistd.h>
#include <utility>

namespace {
  guint attemptTimer = 0;

  void expireAttempt() {
    auto* source = g_main_context_find_source_by_id(g_main_context_default(), attemptTimer);
    if (!source)
      throw std::runtime_error("Wi-Fi attempt has no deadline");
    g_source_set_ready_time(source, 0);
  }
} // namespace

extern "C" guint __real_g_timeout_add(guint, GSourceFunc, gpointer);
extern "C" guint __wrap_g_timeout_add(guint interval, GSourceFunc callback, gpointer data) {
  const auto id = __real_g_timeout_add(interval, callback, data);
  if (interval == 35000)
    attemptTimer = id;
  return id;
}

namespace {
  using namespace std::chrono_literals;
  using greeter::WifiPhase;
  constexpr char name[] = "org.freedesktop.NetworkManager";
  constexpr char manager[] = "/org/freedesktop/NetworkManager";
  constexpr char device[] = "/org/freedesktop/NetworkManager/Devices/1";
  constexpr char ap[] = "/org/freedesktop/NetworkManager/AccessPoint/1";
  constexpr char openAp[] = "/org/freedesktop/NetworkManager/AccessPoint/2";
  constexpr char meshAp[] = "/org/freedesktop/NetworkManager/AccessPoint/3";
  constexpr char saved[] = "/org/freedesktop/NetworkManager/Settings/1";
  constexpr char fresh[] = "/org/freedesktop/NetworkManager/Settings/2";
  constexpr char active[] = "/org/freedesktop/NetworkManager/ActiveConnection/1";
  constexpr char settings[] = "/org/freedesktop/NetworkManager/Settings";
  constexpr char properties[] = "org.freedesktop.DBus.Properties";
  constexpr char deviceInterface[] = "org.freedesktop.NetworkManager.Device";
  constexpr char wireless[] = "org.freedesktop.NetworkManager.Device.Wireless";
  constexpr char settingsInterface[] = "org.freedesktop.NetworkManager.Settings";
  constexpr char profile[] = "org.freedesktop.NetworkManager.Settings.Connection";

  void require(bool ok, const char* text) {
    if (!ok)
      throw std::runtime_error(text);
  }
  template <class F> bool until(F predicate, std::chrono::milliseconds duration = 1500ms) {
    greeter::GlibDispatch glib(g_main_context_default());
    const auto end = std::chrono::steady_clock::now() + duration;
    while (!predicate() && std::chrono::steady_clock::now() < end) {
      int timeout = 10;
      std::vector<pollfd> fds;
      glib.prepare(fds, timeout);
      glib.dispatch(fds, poll(fds.data(), fds.size(), timeout) > 0);
    }
    return predicate();
  }
  GVariant* ssid() { return g_variant_new_fixed_array(G_VARIANT_TYPE_BYTE, "Network", 7, 1); }

  struct Mock {
    GDBusConnection* bus = nullptr;
    std::vector<std::pair<guint, GDBusNodeInfo*>> objects;
    guint owner = 0;
    bool present = false, radio = true, permitted = false, found = true;
    bool owned = false, violation = false, deniedScan = true, exposeSaved = true;
    bool integration = false, inactiveOnCancel = false, bulk = false;
    bool denyActivation = false, personalFirst = false, savedFirst = false, downgrade = false;
    bool reordered = false, extraAps = false, mesh = false, expectScan = false, replaceSsid = false,
         replaceSecurity = false;
    std::vector<std::string> extraApPaths;
    unsigned bulkProfiles = 0, bulkAps = 0;
    std::vector<GDBusMethodInvocation*> held;
    std::vector<std::string> bulkApPaths, bulkProfilePaths;

    static GVariant* pathArray(const std::vector<std::string>& paths) {
      GVariantBuilder list;
      g_variant_builder_init(&list, G_VARIANT_TYPE("ao"));
      for (const auto& path : paths)
        g_variant_builder_add(&list, "o", path.c_str());
      return g_variant_builder_end(&list);
    }
    void enableBulk() {
      bulk = true;
      for (unsigned i = 10; i < 330; ++i) {
        bulkApPaths.push_back(std::string(manager) + "/AccessPoint/" + std::to_string(i));
        bulkProfilePaths.push_back(std::string(settings) + '/' + std::to_string(i));
        object(bulkApPaths.back().c_str(), R"(<interface name="org.freedesktop.DBus.Properties">
          <method name="GetAll"><arg type="s" direction="in"/><arg type="a{sv}" direction="out"/></method>
          </interface>)");
        object(bulkProfilePaths.back().c_str(), R"(<interface name="org.freedesktop.NetworkManager.Settings.Connection">
          <method name="GetSettings"><arg type="a{sa{sv}}" direction="out"/></method></interface>)");
      }
    }
    void releaseReads() {
      for (auto* invocation : std::exchange(held, {}))
        g_dbus_method_invocation_return_dbus_error(invocation, "test.NoData", "No data");
    }
    unsigned adds = 0, savedCalls = 0, deactivates = 0, writes = 0;
    guint activeProperty = 1, personalFlags = 0x400;
    bool wrongKeyMgmt = false;
    GDBusMethodInvocation* pending = nullptr;
    GDBusMethodInvocation* pendingSave = nullptr;
    enum class Call { None, Saved, New } call = Call::None;

    explicit Mock(const char* address) {
      bus = g_dbus_connection_new_for_address_sync(
          address,
          static_cast<GDBusConnectionFlags>(
              G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT | G_DBUS_CONNECTION_FLAGS_MESSAGE_BUS_CONNECTION
          ),
          nullptr, nullptr, nullptr
      );
      require(bus != nullptr, "private bus connection failed");
      object(manager, R"(<interface name="org.freedesktop.NetworkManager">
        <method name="GetDevices"><arg type="ao" direction="out"/></method>
        <method name="GetPermissions"><arg type="a{ss}" direction="out"/></method>
        <method name="ActivateConnection"><arg type="o" direction="in"/><arg type="o" direction="in"/><arg type="o" direction="in"/><arg type="o" direction="out"/></method>
        <method name="AddAndActivateConnection2"><arg type="a{sa{sv}}" direction="in"/><arg type="o" direction="in"/><arg type="o" direction="in"/><arg type="a{sv}" direction="in"/><arg type="o" direction="out"/><arg type="o" direction="out"/><arg type="a{sv}" direction="out"/></method>
        <method name="DeactivateConnection"><arg type="o" direction="in"/></method>
        <property name="WirelessEnabled" type="b" access="read"/>
        <property name="WirelessHardwareEnabled" type="b" access="read"/>
        </interface>)");
      object(
          device,
          R"(<interface name="org.freedesktop.NetworkManager.Device"><property name="DeviceType" type="u" access="read"/><property name="Managed" type="b" access="read"/></interface>)"
      );
      object(device, R"(<interface name="org.freedesktop.NetworkManager.Device.Wireless">
        <property name="ActiveAccessPoint" type="o" access="read"/><property name="AccessPoints" type="ao" access="read"/>
        <method name="RequestScan"><arg type="a{sv}" direction="in"/></method></interface>)");
      for (const auto* path : {ap, openAp, meshAp})
        addAp(path);
      object(active, R"(<interface name="org.freedesktop.NetworkManager.Connection.Active">
        <property name="State" type="u" access="read"/></interface>)");
      object(
          settings,
          R"(<interface name="org.freedesktop.NetworkManager.Settings"><method name="ListConnections"><arg type="ao" direction="out"/></method></interface>)"
      );
      for (const auto* path : {saved, fresh, "/org/freedesktop/NetworkManager/Settings/3"})
        object(path, R"(<interface name="org.freedesktop.NetworkManager.Settings.Connection">
          <method name="GetSettings"><arg type="a{sa{sv}}" direction="out"/></method>
          <method name="GetSecrets"><arg type="s" direction="in"/></method><method name="Delete"/>
          <method name="Update2"><arg type="a{sa{sv}}" direction="in"/><arg type="u" direction="in"/><arg type="a{sv}" direction="in"/><arg type="a{sv}" direction="out"/></method>
          </interface>)");
    }
    ~Mock() {
      stop();
      releaseReads();
      for (auto [id, info] : objects) {
        g_dbus_connection_unregister_object(bus, id);
        g_dbus_node_info_unref(info);
      }
      g_object_unref(bus);
    }
    void start() {
      owner = g_bus_own_name_on_connection(
          bus, name, G_BUS_NAME_OWNER_FLAGS_NONE,
          [](GDBusConnection*, const char*, gpointer data) { static_cast<Mock*>(data)->owned = true; }, nullptr, this,
          nullptr
      );
      require(until([&] { return owned; }), "name not owned");
    }
    void stop() {
      if (owner)
        g_bus_unown_name(std::exchange(owner, 0));
      owned = false;
      if (pending)
        g_dbus_method_invocation_return_dbus_error(std::exchange(pending, nullptr), "test.Stopped", "Stopped");
      if (pendingSave)
        g_dbus_method_invocation_return_dbus_error(std::exchange(pendingSave, nullptr), "test.Stopped", "Stopped");
    }
    void addAp(const char* path) {
      object(path, R"(<interface name="org.freedesktop.NetworkManager.AccessPoint">
        <property name="Ssid" type="ay" access="read"/><property name="WpaFlags" type="u" access="read"/>
        <property name="RsnFlags" type="u" access="read"/><property name="Strength" type="y" access="read"/>
        </interface>)");
    }
    void object(const char* path, const char* xml) {
      auto* info = g_dbus_node_info_new_for_xml((std::string("<node>") + xml + "</node>").c_str(), nullptr);
      require(info != nullptr, "bad mock interface");
      static const GDBusInterfaceVTable vtable{
          [](GDBusConnection*, const char*, const char* p, const char*, const char* method, GVariant* args,
             GDBusMethodInvocation* invocation,
             gpointer data) { static_cast<Mock*>(data)->method(p, method, args, invocation); },
          [](GDBusConnection*, const char*, const char* p, const char*, const char* key, GError**,
             gpointer data) -> GVariant* {
            const auto& mock = *static_cast<Mock*>(data);
            const std::string_view prop = key;
            if (prop == "WirelessEnabled")
              return g_variant_new_boolean(mock.radio);
            if (prop == "WirelessHardwareEnabled" || prop == "Managed")
              return g_variant_new_boolean(true);
            if (prop == "State")
              return g_variant_new_uint32(mock.activeProperty);
            if (prop == "DeviceType")
              return g_variant_new_uint32(2);
            if (prop == "ActiveAccessPoint")
              return g_variant_new_object_path("/");
            if (prop == "AccessPoints") {
              if (mock.bulk)
                return pathArray(mock.bulkApPaths);
              const char* items[] = {openAp, ap, meshAp};
              if (mock.mesh || mock.downgrade || mock.savedFirst || mock.personalFirst) {
                if (!mock.found) {
                  const char* remaining[] = {openAp, meshAp};
                  return g_variant_new_objv(remaining, 2);
                }
                return g_variant_new_objv(items, 3);
              }
              if (mock.extraAps && mock.found)
                return pathArray(mock.extraApPaths);
              return g_variant_new_objv(items, mock.found ? 2 : 1);
            }
            if (prop == "Ssid") {
              if (mock.savedFirst && std::string_view(p) == openAp)
                return g_variant_new_fixed_array(G_VARIANT_TYPE_BYTE, "Open Wi-Fi", 10, 1);
              if (std::string_view(p) == meshAp && (mock.savedFirst || mock.personalFirst)) {
                const std::string_view label = mock.savedFirst ? "Network" : "First Wi-Fi";
                return g_variant_new_fixed_array(G_VARIANT_TYPE_BYTE, label.data(), label.size(), 1);
              }
              if (mock.integration && (std::string_view(p) == ap || std::string_view(p) == meshAp))
                return g_variant_new_fixed_array(
                    G_VARIANT_TYPE_BYTE, mock.replaceSsid && std::string_view(p) == ap ? "Other Wi-Fi" : "Test Wi-Fi",
                    mock.replaceSsid && std::string_view(p) == ap ? 11 : 10, 1
                );
              if (mock.extraAps && std::string_view(p) != openAp) {
                const auto suffix = std::string_view(p).substr(std::string_view(p).rfind('/') + 1);
                return g_variant_new_fixed_array(G_VARIANT_TYPE_BYTE, suffix.data(), suffix.size(), 1);
              }
              return ssid();
            }
            if (prop == "Strength")
              return g_variant_new_byte(
                  std::string_view(p) == ap           ? (mock.reordered ? 99 : 82)
                      : std::string_view(p) == openAp ? 83
                      : std::string_view(p) == meshAp ? 97
                                                      : 81
              );
            if (prop == "RsnFlags")
              return g_variant_new_uint32(
                  mock.downgrade && std::string_view(p) == meshAp ? 0x100
                      : !mock.replaceSecurity && (std::string_view(p) == ap || std::string_view(p) == meshAp)
                      ? mock.personalFlags
                      : 0
              );
            return g_variant_new_uint32(0);
          },
          nullptr,
          {}
      };
      const guint id =
          g_dbus_connection_register_object(bus, path, info->interfaces[0], &vtable, this, nullptr, nullptr);
      require(id, "register mock object failed");
      objects.emplace_back(id, info);
    }
    void method(std::string_view path, std::string_view method, GVariant* args, GDBusMethodInvocation* invocation) {
      GVariant* reply = nullptr;
      if (integration) {
        char* text = g_variant_print(args, FALSE);
        violation |= std::string_view(text).find("synthetic-test-token") != std::string_view::npos;
        g_free(text);
      }
      if (method == "GetDevices") {
        const char* items[] = {device};
        reply = g_variant_new("(@ao)", g_variant_new_objv(items, present ? 1 : 0));
      } else if (method == "GetPermissions") {
        GVariantBuilder dict;
        g_variant_builder_init(&dict, G_VARIANT_TYPE("a{ss}"));
        g_variant_builder_add(
            &dict, "{ss}", "org.freedesktop.NetworkManager.settings.modify.system", permitted ? "yes" : "auth"
        );
        reply = g_variant_new("(a{ss})", &dict);
      } else if (method == "ListConnections") {
        const char* items[] = {saved, "/org/freedesktop/NetworkManager/Settings/3", nullptr};
        reply =
            g_variant_new("(@ao)", bulk ? pathArray(bulkProfilePaths) : g_variant_new_objv(items, exposeSaved ? 2 : 0));
      } else if (bulk && (method == "GetAll" || method == "GetSettings")) {
        ++(method == "GetAll" ? bulkAps : bulkProfiles);
        held.push_back(invocation);
        return;
      } else if (method == "GetSettings") {
        if (path != saved) {
          g_dbus_method_invocation_return_dbus_error(
              invocation, "org.freedesktop.NetworkManager.Settings.PermissionDenied", "Private profile"
          );
          return;
        }
        GVariantBuilder config, wifi;
        g_variant_builder_init(&config, G_VARIANT_TYPE("a{sa{sv}}"));
        g_variant_builder_init(&wifi, G_VARIANT_TYPE("a{sv}"));
        g_variant_builder_add(&wifi, "{sv}", "ssid", ssid());
        g_variant_builder_add(&config, "{s@a{sv}}", "802-11-wireless", g_variant_builder_end(&wifi));
        if (savedFirst) {
          GVariantBuilder security;
          g_variant_builder_init(&security, G_VARIANT_TYPE("a{sv}"));
          g_variant_builder_add(&security, "{sv}", "key-mgmt", g_variant_new_string("sae"));
          g_variant_builder_add(&config, "{s@a{sv}}", "802-11-wireless-security", g_variant_builder_end(&security));
        }
        reply = g_variant_new("(a{sa{sv}})", &config);
      } else if (method == "AddAndActivateConnection2" || method == "ActivateConnection") {
        if (denyActivation) {
          violation = true;
          std::fputs("private NetworkManager received a forbidden activation\n", stderr);
          g_dbus_method_invocation_return_dbus_error(invocation, "test.Unexpected", "Unexpected activation");
          return;
        }
        if (pending)
          violation = true;
        pending = invocation;
        call = method == "ActivateConnection" ? Call::Saved : Call::New;
        if (call == Call::New) {
          ++adds;
          auto* options = g_variant_get_child_value(args, 3);
          const char* persist = "";
          g_variant_lookup(options, "persist", "&s", &persist);
          violation |= std::string_view(persist) != "volatile";
          g_variant_unref(options);
          auto* config = g_variant_get_child_value(args, 0);
          auto* secret = g_variant_lookup_value(config, "802-11-wireless-security", G_VARIANT_TYPE("a{sv}"));
          auto* connection = g_variant_lookup_value(config, "connection", G_VARIANT_TYPE("a{sv}"));
          gboolean autoconnect = TRUE;
          const bool hasAutoconnect = connection && g_variant_lookup(connection, "autoconnect", "b", &autoconnect);
          const char* target;
          g_variant_get_child(args, 2, "&o", &target);
          const bool isOpen = std::string_view(target) == openAp;
          violation |= mesh && std::string_view(target) != meshAp;
          const char* password = "";
          const char* keyMgmt = "";
          if (!isOpen) {
            wrongKeyMgmt |= !secret
                || !g_variant_lookup(secret, "key-mgmt", "&s", &keyMgmt)
                || std::string_view(keyMgmt) != (personalFlags == 0x400 ? "sae" : "wpa-psk");
            violation |= wrongKeyMgmt;
          }
          violation |= !hasAutoconnect || (!autoconnect != isOpen);
          violation |= isOpen ? secret != nullptr
                              : !secret
                  || !g_variant_lookup(secret, "psk", "&s", &password)
                  || std::string_view(password) != "new-test-pass";
          g_clear_pointer(&connection, g_variant_unref);
          g_clear_pointer(&secret, g_variant_unref);
          g_variant_unref(config);
          if (integration) {
            std::puts(violation ? "invalid" : "activation held");
            std::fflush(stdout);
          }
        } else {
          ++savedCalls;
          const char *target, *card, *point;
          g_variant_get(args, "(&o&o&o)", &target, &card, &point);
          violation |= std::string_view(target) != saved || std::string_view(point) != openAp;
        }
        return;
      } else if (method == "DeactivateConnection") {
        ++deactivates;
        if (inactiveOnCancel) {
          g_dbus_method_invocation_return_dbus_error(
              invocation, "org.freedesktop.NetworkManager.ConnectionNotActive", "Not active"
          );
          return;
        }
        const char* target;
        g_variant_get(args, "(&o)", &target);
        violation |= std::string_view(target) != active;
        reply = g_variant_new("()");
      } else if (method == "Update2") {
        ++writes;
        auto* config = g_variant_get_child_value(args, 0);
        auto* flags = g_variant_get_child_value(args, 1);
        violation |= path != fresh || g_variant_n_children(config) != 0 || g_variant_get_uint32(flags) != 1;
        g_variant_unref(config);
        g_variant_unref(flags);
        pendingSave = invocation;
        return;
      } else if (method == "RequestScan") {
        if (integration && expectScan) {
          std::puts("rescan requested");
          std::fflush(stdout);
        }
        auto* options = g_variant_get_child_value(args, 0);
        violation |= g_variant_n_children(options) != 0;
        g_variant_unref(options);
        if (deniedScan) {
          g_dbus_method_invocation_return_dbus_error(invocation, "test.Refused", "Refused");
          return;
        }
        reply = g_variant_new("()");
      } else {
        violation = true;
        g_dbus_method_invocation_return_dbus_error(invocation, "test.Forbidden", "Forbidden");
        return;
      }
      g_dbus_method_invocation_return_value(invocation, reply);
    }
    void activationReply() {
      require(pending, "no activation request pending");
      g_dbus_method_invocation_return_value(
          std::exchange(pending, nullptr),
          call == Call::Saved
              ? g_variant_new("(o)", active)
              : g_variant_new("(oo@a{sv})", fresh, active, g_variant_new_array(G_VARIANT_TYPE("{sv}"), nullptr, 0))
      );
    }
    void saveSuccess() {
      g_dbus_method_invocation_return_value(
          std::exchange(pendingSave, nullptr),
          g_variant_new("(@a{sv})", g_variant_new_array(G_VARIANT_TYPE("{sv}"), nullptr, 0))
      );
    }
    void saveFailure() {
      g_dbus_method_invocation_return_dbus_error(std::exchange(pendingSave, nullptr), "test.Refused", "Refused");
    }
    void activeState(guint next, guint reason, const char* path = active) {
      g_dbus_connection_emit_signal(
          bus, nullptr, path, "org.freedesktop.NetworkManager.Connection.Active", "StateChanged",
          g_variant_new("(uu)", next, reason), nullptr
      );
    }
    void state(guint next, guint reason) {
      g_dbus_connection_emit_signal(
          bus, nullptr, device, deviceInterface, "StateChanged", g_variant_new("(uuu)", next, 70U, reason), nullptr
      );
    }
    void remove() {
      g_dbus_connection_emit_signal(
          bus, nullptr, settings, settingsInterface, "ConnectionRemoved", g_variant_new("(o)", fresh), nullptr
      );
    }
    void changed(const char* path, const char* iface, const char* key, GVariant* value) {
      GVariantBuilder values;
      g_variant_builder_init(&values, G_VARIANT_TYPE("a{sv}"));
      g_variant_builder_add(&values, "{sv}", key, value);
      g_dbus_connection_emit_signal(
          bus, nullptr, path, properties, "PropertiesChanged",
          g_variant_new("(sa{sv}@as)", iface, &values, g_variant_new_strv(nullptr, 0)), nullptr
      );
    }
  };
} // namespace

int main(int argc, char** argv) {
  try {
    if (argc == 3 && std::string_view(argv[1]) == "--integration" && std::string_view(argv[2]).starts_with("unix:")) {
      Mock mock(argv[2]);
      mock.present = mock.permitted = mock.integration = true;
      mock.extraApPaths = {openAp, ap};
      for (unsigned i = 10; i < 20; ++i) {
        mock.extraApPaths.push_back(std::string(manager) + "/AccessPoint/" + std::to_string(i));
        mock.addAp(mock.extraApPaths.back().c_str());
      }
      mock.start();
      bool logindOwned = false;
      const auto logind = g_bus_own_name_on_connection(
          mock.bus, "org.freedesktop.login1", G_BUS_NAME_OWNER_FLAGS_NONE,
          [](GDBusConnection*, const char*, gpointer data) { *static_cast<bool*>(data) = true; }, nullptr, &logindOwned,
          nullptr
      );
      require(until([&] { return logindOwned; }), "mock logind name not owned");
      std::puts("ready");
      std::fflush(stdout);
      g_unix_fd_add(
          STDIN_FILENO, static_cast<GIOCondition>(G_IO_IN | G_IO_HUP),
          [](gint fd, GIOCondition, gpointer data) -> gboolean {
            auto& fixture = *static_cast<Mock*>(data);
            char command;
            if (read(fd, &command, 1) != 1 || command == 'q') {
              fixture.integration = false;
              return G_SOURCE_REMOVE;
            }
            if (std::string_view("!bfwhe").find(command) != std::string_view::npos) {
              fixture.denyActivation = true;
              if (command == '!' || command == 'b' || command == 'f') {
                fixture.savedFirst = command == 'b';
                fixture.personalFirst = command == 'f';
                fixture.changed(device, wireless, "AccessPoints", g_variant_new_objv(nullptr, 0));
              } else if (command == 'w') {
                fixture.radio = false;
                fixture.changed(manager, name, "WirelessEnabled", g_variant_new_boolean(false));
              } else if (command == 'h') {
                fixture.present = false;
                g_dbus_connection_emit_signal(
                    fixture.bus, nullptr, manager, name, "DeviceRemoved", g_variant_new("(o)", device), nullptr
                );
              } else if (command == 'e') {
                fixture.downgrade = true;
                fixture.changed(device, wireless, "AccessPoints", g_variant_new_objv(nullptr, 0));
              }
              return G_SOURCE_CONTINUE;
            }
            if (command == 'j') {
              fixture.present = true;
              if (!fixture.owned)
                fixture.start();
              fixture.changed(manager, name, "WirelessEnabled", g_variant_new_boolean(true));
              return G_SOURCE_CONTINUE;
            }
            if (command == 'd') {
              fixture.stop();
              return G_SOURCE_CONTINUE;
            }
            if (std::string_view("onlamuvg").find(command) != std::string_view::npos) {
              fixture.expectScan = command == 'l' || command == 'a';
              fixture.replaceSsid = command == 'u';
              fixture.replaceSecurity = command == 'v';
              fixture.mesh = command == 'm';
              fixture.reordered = command == 'o';
              fixture.found = command != 'l';
              fixture.extraAps = command == 'a';
              if (command == 'g') {
                fixture.radio = false;
                fixture.changed(manager, name, "WirelessEnabled", g_variant_new_boolean(false));
              } else if (command == 'a') {
                fixture.radio = true;
                fixture.changed(manager, name, "WirelessEnabled", g_variant_new_boolean(true));
              }
              fixture.changed(device, wireless, "AccessPoints", g_variant_new_objv(nullptr, 0));
              return G_SOURCE_CONTINUE;
            }
            g_dbus_connection_emit_signal(
                fixture.bus, nullptr, "/org/freedesktop/login1", "org.freedesktop.login1.Manager", "PrepareForSleep",
                g_variant_new("(b)", command == 's'), nullptr
            );
            return G_SOURCE_CONTINUE;
          },
          &mock
      );
      while (mock.integration)
        g_main_context_iteration(nullptr, TRUE);
      g_bus_unown_name(logind);
      return mock.violation ? 1 : 0;
    }
    require(
        greeter::wifiDisplayName(
            "a\n\xff\xe2\x80\xae"
            "b"
        ) == "a���b",
        "unsafe SSID text survived"
    );
    require(
        !greeter::validWifiPassphrase("short")
            && !greeter::validWifiPassphrase(std::string(65, 'x'))
            && !greeter::validWifiPassphrase("café-test")
            && greeter::validWifiPassphrase(std::string(64, 'a')),
        "wrong credential bounds"
    );
    auto* bus = g_test_dbus_new(G_TEST_DBUS_NONE);
    g_test_dbus_up(bus);
    const char* address = g_test_dbus_get_bus_address(bus);
    g_setenv("DBUS_SYSTEM_BUS_ADDRESS", address, true);
    {
      Mock mock(address);
      mock.start();
      int updates = 0;
      greeter::WifiService wifi([&] { ++updates; });
      require(until([&] { return updates > 0; }) && !wifi.status().available, "missing Wi-Fi device was exposed");
      mock.present = true;
      mock.radio = false;
      mock.changed(manager, name, "WirelessEnabled", g_variant_new_boolean(false));
      require(until([&] { return wifi.status().available; }) && !wifi.status().radio, "radio status lost");
      mock.radio = true;
      mock.changed(manager, name, "WirelessEnabled", g_variant_new_boolean(true));
      require(until([&] { return wifi.status().networks.size() == 2; }), "network list missing security variants");
      require(wifi.status().networks[0].saved != wifi.status().networks[1].saved, "profile matched only by SSID");
      auto connect = [&](const char* path, bool allowOpen = false) {
        std::string pass = path == ap ? "new-test-pass" : "";
        wifi.connect(
            {"Network", path == ap ? greeter::WifiSecurity::Personal : greeter::WifiSecurity::Open}, allowOpen, pass
        );
        require(pass.empty(), "caller password retained");
      };
      connect(ap);
      require(wifi.status().phase == WifiPhase::Idle && mock.adds == 0, "no-permission join attempted");
      connect(openAp, true);
      require(until([&] { return mock.pending; }), "saved activation missing");
      mock.activationReply();
      mock.activeState(4, 9);
      require(
          until([&] { return wifi.status().phase == WifiPhase::Idle; }) && mock.writes == 0,
          "saved failure tried to write"
      );
      wifi.scan();
      require(until([&] { return wifi.status().message.starts_with("Couldn't scan"); }), "scan refusal missing");
      mock.permitted = true;
      mock.changed(manager, name, "WirelessEnabled", g_variant_new_boolean(true));
      require(until([&] { return wifi.status().canCreate; }), "creation permission not refreshed");
      connect(ap);
      require(until([&] { return mock.pending; }), "new activation missing");
      require(!mock.wrongKeyMgmt, "wrong key-mgmt for SAE-only AP");
      mock.state(120, 7);
      mock.activeState(4, 0);
      mock.activationReply();
      require(
          until([&] { return wifi.status().phase == WifiPhase::Cleaning; })
              && wifi.status().message.find("password") != std::string::npos,
          "early device reason 7 lost"
      );
      connect(ap);
      require(mock.adds == 1, "retry ran before removal");
      mock.personalFlags = 0x100;
      mock.remove();
      require(until([&] { return wifi.status().phase == WifiPhase::Idle; }), "retry not unblocked");
      const int beforePskRefresh = updates;
      require(until([&] { return updates > beforePskRefresh; }), "PSK flags did not refresh");
      connect(ap);
      require(until([&] { return mock.pending; }), "retry not sent");
      wifi.cancel();
      mock.state(100, 0);
      mock.activationReply();
      require(
          until([&] { return mock.deactivates == 1; }) && mock.writes == 0, "early cancel saved or failed to deactivate"
      );
      mock.remove();
      require(until([&] { return wifi.status().phase == WifiPhase::Idle; }), "cancel cleanup lost");
      connect(ap);
      require(until([&] { return mock.pending; }), "activation not sent");
      mock.activeState(2, 0, "/org/freedesktop/NetworkManager/ActiveConnection/99");
      mock.activationReply();
      mock.state(100, 0);
      require(!until([&] { return mock.pendingSave; }, 60ms), "unrelated activation triggered a save");
      mock.activeState(2, 0);
      require(
          until([&] { return mock.pendingSave; }) && wifi.status().phase == WifiPhase::Saving,
          "connected before save reply"
      );
      mock.saveFailure();
      require(
          until([&] { return wifi.status().message == "Couldn't save the network. Sign in to manage Wi-Fi."; }),
          "save failure lost"
      );
      connect(ap);
      require(until([&] { return mock.pending; }), "timeout test could not start");
      expireAttempt();
      require(
          until([&] { return wifi.status().message == "Connection timed out."; }), "hung activation stayed connecting"
      );
      const auto beforeTimeout = mock.deactivates;
      mock.activationReply();
      require(until([&] { return mock.deactivates == beforeTimeout + 1; }), "late activation escaped timeout cleanup");
      mock.remove();
      require(until([&] { return wifi.status().phase == WifiPhase::Idle; }), "timeout cleanup did not unblock retry");

      connect(ap);
      require(until([&] { return mock.pending; }), "cancel during save could not start");
      mock.activationReply();
      mock.activeState(2, 0);
      require(until([&] { return mock.pendingSave; }), "cancel test did not reach a pending save");
      const auto beforeCancel = mock.deactivates;
      wifi.cancel();
      require(until([&] { return mock.deactivates == beforeCancel + 1; }), "cancel during save did not deactivate");
      mock.remove();
      require(until([&] { return wifi.status().phase == WifiPhase::Idle; }), "cancelled save did not unblock retry");
      connect(ap);
      require(until([&] { return mock.pending; }), "could not retry after cancelling save");
      mock.activationReply();
      mock.saveSuccess();
      require(
          !until([&] { return wifi.status().phase != WifiPhase::Connecting; }, 70ms),
          "stale save reply completed a different attempt"
      );
      wifi.cancel();
      mock.remove();
      require(until([&] { return wifi.status().phase == WifiPhase::Idle; }), "retry cleanup did not finish");

      connect(ap);
      require(until([&] { return mock.pending; }), "restart test could not start");
      mock.stop();
      require(until([&] { return !wifi.status().available; }), "vanished NetworkManager left stale state");
      mock.start();
      require(
          until([&] { return wifi.status().available; }) && wifi.status().phase == WifiPhase::Idle,
          "restart did not recover"
      );
      mock.found = false;
      mock.changed(device, wireless, "AccessPoints", g_variant_new_objv(nullptr, 0));
      require(until([&] { return wifi.status().networks.size() == 1; }), "vanished access point retained");
      connect(ap);
      require(wifi.status().message.find("no longer available") != std::string::npos, "vanished network was joined");
      mock.exposeSaved = false;
      mock.changed(manager, name, "WirelessEnabled", g_variant_new_boolean(true));
      require(until([&] { return !wifi.status().networks.front().saved; }), "saved profile did not vanish");
      mock.inactiveOnCancel = true;
      connect(openAp, true);
      require(until([&] { return mock.pending; }), "inactive cancellation did not start");
      mock.activationReply();
      wifi.cancel();
      require(
          until([&] { return wifi.status().phase == WifiPhase::Idle; })
              && wifi.status().message == "Connection cancelled.",
          "not-active reply did not release cancellation without the cleanup deadline"
      );
      mock.inactiveOnCancel = false;
      connect(openAp, true);
      require(until([&] { return mock.pending; }), "cleanup deadline activation did not start");
      mock.activationReply();
      const auto beforeCleanup = mock.deactivates;
      wifi.cancel();
      require(
          until([&] { return mock.deactivates == beforeCleanup + 1; }) && wifi.status().phase == WifiPhase::Cancelling,
          "fresh profile did not wait for cleanup"
      );
      expireAttempt();
      require(
          until([&] { return wifi.status().message.starts_with("Wi-Fi cleanup timed out"); }),
          "cleanup deadline stuck in cancellation"
      );
      require(wifi.status().phase == WifiPhase::Idle, "cleanup deadline did not release attempt");
      const auto previousAdds = mock.adds;
      connect(openAp);
      require(
          wifi.status().phase == WifiPhase::Idle && mock.adds == previousAdds, "open network joined without consent"
      );
      connect(openAp, true);
      require(until([&] { return mock.adds == previousAdds + 1; }), "confirmed open network did not activate");
      mock.activeProperty = 2;
      mock.activationReply();
      require(
          until([&] { return mock.pendingSave; }) && wifi.status().phase == WifiPhase::Saving,
          "open profile was not saved after reading the active connection state"
      );
      mock.saveSuccess();
      require(
          until([&] { return wifi.status().message == "Connected."; }), "successful save did not report connection"
      );
      connect(openAp, true);
      require(until([&] { return mock.pending; }), "device removal activation did not start");
      mock.present = false;
      g_dbus_connection_emit_signal(
          mock.bus, nullptr, manager, name, "DeviceRemoved", g_variant_new("(o)", device), nullptr
      );
      require(
          until([&] { return !wifi.status().available && wifi.status().phase == WifiPhase::Idle; }),
          "removed device left a pending join"
      );
      const auto beforeRemoval = mock.deactivates;
      mock.activationReply();
      require(
          until([&] { return mock.deactivates == beforeRemoval + 1; }), "late reply after device removal was ignored"
      );
      require(!mock.violation && mock.savedCalls == 1 && mock.writes == 3, "forbidden or malformed D-Bus request");
    }
    {
      Mock mock(address);
      mock.present = true;
      mock.enableBulk();
      mock.start();
      greeter::WifiService wifi([] {});
      while (mock.bulkAps + mock.bulkProfiles < 512) {
        require(until([&] { return mock.held.size() >= 16; }), "bulk request queue stalled");
        require(!until([&] { return mock.held.size() > 16; }, 20ms), "refresh exceeded 16 concurrent reads");
        mock.releaseReads();
      }
      require(mock.bulkAps == 256 && mock.bulkProfiles == 256, "refresh did not respect the AP and profile list caps");
      require(until([&] { return wifi.status().available; }), "bulk refresh did not publish its result");
    }
    g_test_dbus_down(bus);
    g_object_unref(bus);
  } catch (const std::exception& error) {
    std::fprintf(stderr, "Wi-Fi service: %s\n", error.what());
    return 1;
  }
}
