#pragma once

#include <functional>
#include <gio/gio.h>

// Subscribes to logind PrepareForSleep and invokes the callback on resume.
class LogindResumeMonitor {
public:
  using Callback = std::function<void()>;

  LogindResumeMonitor() = default;
  ~LogindResumeMonitor();

  LogindResumeMonitor(const LogindResumeMonitor&) = delete;
  LogindResumeMonitor& operator=(const LogindResumeMonitor&) = delete;

  void start(Callback onResume);
  void stop();

private:
  void unsubscribe();

  Callback m_onResume;
  GDBusConnection* m_connection = nullptr;
  guint m_watch = 0;
  guint m_subscription = 0;
};
