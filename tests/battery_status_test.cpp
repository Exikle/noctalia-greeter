#include "greeter/battery_status.h"
#include "greeter/glib_dispatch.h"

#include <array>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <string_view>
#include <utility>

namespace {
  using namespace std::chrono_literals;
  using greeter::BatteryState;
  constexpr auto busName = "org.freedesktop.UPower";
  constexpr auto devicePath = "/org/freedesktop/UPower/devices/DisplayDevice";
  constexpr auto deviceInterface = "org.freedesktop.UPower.Device";

  void require(bool condition, const char* message) {
    if (!condition)
      throw std::runtime_error(message);
  }

  template <class Predicate> bool runUntil(Predicate done, std::chrono::milliseconds duration) {
    greeter::GlibDispatch glib(g_main_context_default());
    const auto deadline = std::chrono::steady_clock::now() + duration;
    while (!done() && std::chrono::steady_clock::now() < deadline) {
      int timeout = 20;
      std::vector<pollfd> fds;
      glib.prepare(fds, timeout);
      glib.dispatch(fds, poll(fds.data(), fds.size(), timeout) > 0);
    }
    return done();
  }

  struct Mock {
    GDBusConnection* connection;
    GDBusNodeInfo* info = nullptr;
    guint object = 0, owner = 0;
    bool owned = false;
    bool present = true;
    bool charging = false;
    unsigned calls = 0;

    explicit Mock(const char* address)
        : connection(g_dbus_connection_new_for_address_sync(
              address,
              static_cast<GDBusConnectionFlags>(
                  G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT | G_DBUS_CONNECTION_FLAGS_MESSAGE_BUS_CONNECTION
              ),
              nullptr, nullptr, nullptr
          )) {
      require(connection != nullptr, "could not connect to private bus");
    }
    ~Mock() {
      stop();
      g_clear_pointer(&info, g_dbus_node_info_unref);
      g_object_unref(connection);
    }
    void start(bool hung) {
      if (!hung) {
        info = g_dbus_node_info_new_for_xml(
            "<node><interface name='org.freedesktop.UPower.Device'>"
            "<property name='IsPresent' type='b' access='read'/>"
            "<property name='Type' type='u' access='read'/>"
            "<property name='Percentage' type='d' access='read'/>"
            "<property name='State' type='u' access='read'/>"
            "</interface></node>",
            nullptr
        );
        static const GDBusInterfaceVTable callbacks{
            nullptr,
            [](GDBusConnection*, const char*, const char*, const char*, const char* name, GError**,
               gpointer data) -> GVariant* {
              const auto& mock = *static_cast<Mock*>(data);
              if (g_str_equal(name, "IsPresent"))
                return g_variant_new_boolean(mock.present);
              if (g_str_equal(name, "Type"))
                return g_variant_new_uint32(2);
              if (g_str_equal(name, "Percentage"))
                return g_variant_new_double(68);
              return g_variant_new_uint32(mock.charging ? 1 : 2);
            },
            nullptr,
            {}
        };
        object = g_dbus_connection_register_object(
            connection, devicePath, info->interfaces[0], &callbacks, this, nullptr, nullptr
        );
        require(object != 0, "could not register mock battery properties");
      } else {
        // Returning no reply simulates a service that acquired its name but stopped responding.
        info = g_dbus_node_info_new_for_xml(
            "<node><interface name='org.freedesktop.DBus.Properties'>"
            "<method name='GetAll'><arg type='s' direction='in'/><arg type='a{sv}' direction='out'/></method>"
            "</interface></node>",
            nullptr
        );
        static const GDBusInterfaceVTable callbacks{
            [](GDBusConnection*, const char*, const char*, const char*, const char*, GVariant*,
               GDBusMethodInvocation* invocation, gpointer data) {
              ++static_cast<Mock*>(data)->calls;
              g_object_unref(invocation);
            },
            nullptr,
            nullptr,
            {}
        };
        object = g_dbus_connection_register_object(
            connection, devicePath, info->interfaces[0], &callbacks, this, nullptr, nullptr
        );
        require(object != 0, "could not register mock hung service");
      }
      owner = g_bus_own_name_on_connection(
          connection, busName, G_BUS_NAME_OWNER_FLAGS_NONE,
          [](GDBusConnection*, const char*, gpointer data) { static_cast<Mock*>(data)->owned = true; }, nullptr, this,
          nullptr
      );
      require(runUntil([this] { return owned; }, 2s), "mock could not acquire name");
    }
    void stop() {
      if (owner)
        g_bus_unown_name(std::exchange(owner, 0));
      if (object)
        g_dbus_connection_unregister_object(connection, std::exchange(object, 0));
      g_clear_pointer(&info, g_dbus_node_info_unref);
      owned = false;
    }
    void changed() {
      GVariantBuilder changes, invalidated;
      g_variant_builder_init(&changes, G_VARIANT_TYPE("a{sv}"));
      g_variant_builder_init(&invalidated, G_VARIANT_TYPE("as"));
      g_variant_builder_add(&invalidated, "s", "State");
      require(
          g_dbus_connection_emit_signal(
              connection, nullptr, devicePath, "org.freedesktop.DBus.Properties", "PropertiesChanged",
              g_variant_new("(sa{sv}as)", deviceInterface, &changes, &invalidated), nullptr
          ),
          "could not emit property change"
      );
    }
  };
} // namespace

int main(int argc, char** argv) {
  try {
    if (argc == 2 && std::string_view(argv[1]) == "--mock-upower") {
      Mock mock(g_getenv("DBUS_STARTER_ADDRESS"));
      mock.start(false);
      runUntil([&] { return g_dbus_connection_is_closed(mock.connection); }, 10s);
      return 0;
    }
    for (const auto& [percentage, icon] : std::array{
             std::pair{0.0, "battery-0"}, std::pair{10.0, "battery-1"}, std::pair{30.0, "battery-2"},
             std::pair{55.0, "battery-3"}, std::pair{85.0, "battery-4"}
         })
      require(greeter::batteryGlyph({percentage, BatteryState::Discharging}) == icon, "wrong level glyph");
    require(greeter::batteryGlyph({55, BatteryState::Charging}) == "battery-charging", "wrong charging glyph");
    require(greeter::batteryGlyph({55, BatteryState::PendingCharge}) == "battery-plugged", "wrong plugged glyph");
    require(greeter::batteryGlyph({100, BatteryState::FullyCharged}) == "battery-plugged", "wrong full glyph");
    require(greeter::batteryGlyph({0, BatteryState::Unknown}) == "battery-exclamation", "wrong unknown glyph");

    auto* bus = g_test_dbus_new(G_TEST_DBUS_NONE);
    g_test_dbus_up(bus);
    const auto* address = g_test_dbus_get_bus_address(bus);
    g_setenv("DBUS_SYSTEM_BUS_ADDRESS", address, true);
    {
      std::optional<greeter::BatteryStatus> status;
      greeter::BatteryMonitor monitor([&](auto value) { status = value; });
      require(!runUntil([&] { return status.has_value(); }, 50ms), "missing UPower showed a battery");
      Mock mock(address);
      mock.start(true);
      require(runUntil([&] { return mock.calls == 1; }, 2s), "monitor did not query hung UPower");
      require(!runUntil([&] { return status.has_value(); }, 1600ms), "hung UPower showed a battery");
      mock.stop();
      mock.start(false);
      require(
          runUntil([&] { return status && status->state == BatteryState::Discharging; }, 2s), "restart was not observed"
      );
      require(status->percentage == 68, "percentage was not read");
      mock.charging = true;
      mock.changed();
      require(runUntil([&] { return status && status->state == BatteryState::Charging; }, 2s), "charging update lost");
      mock.present = false;
      mock.changed();
      require(runUntil([&] { return !status; }, 2s), "absent hardware was not hidden");
      mock.present = true;
      mock.changed();
      require(runUntil([&] { return status.has_value(); }, 2s), "present hardware was not restored");
      mock.stop();
      require(runUntil([&] { return !status; }, 2s), "vanished UPower left stale battery");
    }
    {
      Mock mock(address);
      mock.start(true);
      unsigned replies = 0;
      {
        greeter::BatteryMonitor monitor([&](auto) { ++replies; });
        require(runUntil([&] { return mock.calls == 1; }, 2s), "destruction test did not reach a pending call");
      }
      const auto oldReplies = replies;
      require(!runUntil([&] { return replies != oldReplies; }, 50ms), "callback ran after monitor destruction");
    }
    g_test_dbus_down(bus);
    g_object_unref(bus);

    const auto executable = std::filesystem::canonical("/proc/self/exe");
    char* temporary = g_dir_make_tmp("greeter-upower-XXXXXX", nullptr);
    require(temporary != nullptr, "could not create activation fixture directory");
    const std::filesystem::path directory(temporary);
    g_free(temporary);
    std::ofstream(directory / "org.freedesktop.UPower.service")
        << "[D-BUS Service]\nName="
        << busName
        << "\nExec="
        << executable.string()
        << " --mock-upower\n";
    bus = g_test_dbus_new(G_TEST_DBUS_NONE);
    g_test_dbus_add_service_dir(bus, directory.c_str());
    g_test_dbus_up(bus);
    g_setenv("DBUS_SYSTEM_BUS_ADDRESS", g_test_dbus_get_bus_address(bus), true);
    bool activated = false;
    {
      greeter::BatteryMonitor monitor([&](auto value) { activated = value && value->percentage == 68; });
      runUntil([&] { return activated; }, 2s);
    }
    g_test_dbus_down(bus);
    g_object_unref(bus);
    std::filesystem::remove_all(directory);
    require(activated, "UPower was not D-Bus activated by the monitor");
  } catch (const std::exception& error) {
    std::fprintf(stderr, "battery status: %s\n", error.what());
    return 1;
  }
}
