#include "greeter/battery_status.h"

#include <array>
#include <cmath>
#include <utility>

namespace greeter {
  namespace {
    constexpr char kBusName[] = "org.freedesktop.UPower";
    constexpr char kDevicePath[] = "/org/freedesktop/UPower/devices/DisplayDevice";
    constexpr char kDeviceInterface[] = "org.freedesktop.UPower.Device";
    constexpr char kProperties[] = "org.freedesktop.DBus.Properties";
    constexpr int kTimeoutMs = 1500;

    std::optional<BatteryStatus> parseStatus(GVariant* reply) {
      if (!reply)
        return std::nullopt;
      auto* properties = g_variant_get_child_value(reply, 0);
      gboolean present = FALSE;
      guint type = 0, state = 0;
      double percentage = 0;
      const bool valid = g_variant_lookup(properties, "IsPresent", "b", &present)
          && present
          && g_variant_lookup(properties, "Type", "u", &type)
          && type == 2
          && g_variant_lookup(properties, "Percentage", "d", &percentage)
          && std::isfinite(percentage)
          && percentage >= 0
          && percentage <= 100;
      g_variant_lookup(properties, "State", "u", &state);
      g_variant_unref(properties);
      if (!valid)
        return std::nullopt;
      return BatteryStatus{percentage, state <= 6 ? static_cast<BatteryState>(state) : BatteryState::Unknown};
    }

    struct Request {
      BatteryMonitor* monitor;
      std::weak_ptr<int> lifetime;
      GCancellable* cancellable;
      ~Request() { g_object_unref(cancellable); }
    };
  } // namespace

  std::string_view batteryGlyph(BatteryStatus status) {
    if (status.state == BatteryState::Charging)
      return "battery-charging";
    if (status.state == BatteryState::FullyCharged || status.state == BatteryState::PendingCharge)
      return "battery-plugged";
    if (status.state == BatteryState::Unknown && status.percentage <= 0)
      return "battery-exclamation";
    constexpr std::array levels{85, 55, 30, 10, 0};
    constexpr std::array icons{"battery-4", "battery-3", "battery-2", "battery-1", "battery-0"};
    for (std::size_t i = 0; i < levels.size(); ++i)
      if (status.percentage >= levels[i])
        return icons[i];
    return icons.back();
  }

  std::string_view batteryStateLabel(BatteryState state) {
    switch (state) {
    case BatteryState::Charging:
      return "Charging";
    case BatteryState::Discharging:
      return "On battery";
    case BatteryState::Empty:
      return "Empty";
    case BatteryState::FullyCharged:
      return "Fully charged";
    case BatteryState::PendingCharge:
      return "Plugged in, not charging";
    case BatteryState::PendingDischarge:
      return "Pending discharge";
    default:
      return "Charging state unknown";
    }
  }

  BatteryMonitor::BatteryMonitor(Callback callback) : m_callback(std::move(callback)) {
    m_watch = g_bus_watch_name(
        G_BUS_TYPE_SYSTEM, kBusName, G_BUS_NAME_WATCHER_FLAGS_AUTO_START,
        [](GDBusConnection* connection, const char*, const char* owner, gpointer data) {
          auto& monitor = *static_cast<BatteryMonitor*>(data);
          monitor.m_connection = G_DBUS_CONNECTION(g_object_ref(connection));
          monitor.m_owner = owner;
          monitor.m_subscription = g_dbus_connection_signal_subscribe(
              connection, owner, kProperties, "PropertiesChanged", kDevicePath, kDeviceInterface,
              G_DBUS_SIGNAL_FLAGS_NONE,
              [](GDBusConnection*, const char*, const char*, const char*, const char*, GVariant*, gpointer signalData) {
                static_cast<BatteryMonitor*>(signalData)->refresh();
              },
              data, nullptr
          );
          monitor.refresh();
        },
        [](GDBusConnection*, const char*, gpointer data) {
          auto& monitor = *static_cast<BatteryMonitor*>(data);
          monitor.clearOwner();
          monitor.publish(std::nullopt);
        },
        this, nullptr
    );
  }

  BatteryMonitor::~BatteryMonitor() {
    m_lifetime.reset();
    g_bus_unwatch_name(m_watch);
    clearOwner();
  }

  void BatteryMonitor::clearOwner() {
    if (m_request) {
      g_cancellable_cancel(m_request);
      g_clear_object(&m_request);
    }
    m_refreshPending = false;
    if (m_connection) {
      g_dbus_connection_signal_unsubscribe(m_connection, m_subscription);
      g_clear_object(&m_connection);
    }
  }

  void BatteryMonitor::refresh() {
    if (!m_connection)
      return;
    if (m_request) {
      m_refreshPending = true;
      return;
    }
    m_request = g_cancellable_new();
    g_dbus_connection_call(
        m_connection, m_owner.c_str(), kDevicePath, kProperties, "GetAll", g_variant_new("(s)", kDeviceInterface),
        G_VARIANT_TYPE("(a{sv})"), G_DBUS_CALL_FLAGS_NO_AUTO_START, kTimeoutMs, m_request,
        [](GObject* connection, GAsyncResult* result, gpointer data) {
          const std::unique_ptr<Request> request(static_cast<Request*>(data));
          auto* reply = g_dbus_connection_call_finish(G_DBUS_CONNECTION(connection), result, nullptr);
          const auto status = parseStatus(reply);
          g_clear_pointer(&reply, g_variant_unref);
          if (request->lifetime.expired() || request->monitor->m_request != request->cancellable)
            return;
          auto& monitor = *request->monitor;
          g_clear_object(&monitor.m_request);
          if (std::exchange(monitor.m_refreshPending, false))
            monitor.refresh();
          monitor.publish(status);
        },
        new Request{this, m_lifetime, G_CANCELLABLE(g_object_ref(m_request))}
    );
  }

  void BatteryMonitor::publish(std::optional<BatteryStatus> status) {
    if (status != m_status) {
      m_status = status;
      m_callback(status);
    }
  }
} // namespace greeter
