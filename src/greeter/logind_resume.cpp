#include "greeter/logind_resume.h"

#include "core/log.h"

namespace {
  constexpr Logger kLog("logind-resume");
  constexpr char kLoginBusName[] = "org.freedesktop.login1";
  constexpr char kLoginObjectPath[] = "/org/freedesktop/login1";
  constexpr char kLoginInterface[] = "org.freedesktop.login1.Manager";
} // namespace

LogindResumeMonitor::~LogindResumeMonitor() { stop(); }

void LogindResumeMonitor::start(Callback onResume) {
  stop();
  m_onResume = std::move(onResume);
  m_watch = g_bus_watch_name(
      G_BUS_TYPE_SYSTEM, kLoginBusName, G_BUS_NAME_WATCHER_FLAGS_NONE,
      [](GDBusConnection* connection, const char*, const char* owner, gpointer data) {
        auto& monitor = *static_cast<LogindResumeMonitor*>(data);
        monitor.m_connection = G_DBUS_CONNECTION(g_object_ref(connection));
        monitor.m_subscription = g_dbus_connection_signal_subscribe(
            connection, owner, kLoginInterface, "PrepareForSleep", kLoginObjectPath, nullptr, G_DBUS_SIGNAL_FLAGS_NONE,
            [](GDBusConnection*, const char*, const char*, const char*, const char*, GVariant* parameters,
               gpointer signalData) {
              gboolean sleeping = FALSE;
              g_variant_get(parameters, "(b)", &sleeping);
              if (!sleeping) {
                kLog.info("system resumed from sleep; restarting greeter session");
                static_cast<LogindResumeMonitor*>(signalData)->m_onResume();
              }
            },
            data, nullptr
        );
        kLog.info("watching logind PrepareForSleep to restart greeter on resume");
      },
      [](GDBusConnection*, const char*, gpointer data) { static_cast<LogindResumeMonitor*>(data)->unsubscribe(); },
      this, nullptr
  );
}

void LogindResumeMonitor::unsubscribe() {
  if (m_connection != nullptr) {
    g_dbus_connection_signal_unsubscribe(m_connection, m_subscription);
    g_clear_object(&m_connection);
  }
}

void LogindResumeMonitor::stop() {
  if (m_watch != 0) {
    g_bus_unwatch_name(m_watch);
    m_watch = 0;
  }
  unsubscribe();
  m_onResume = nullptr;
}
