#pragma once

#include <algorithm>
#include <glib.h>
#include <poll.h>
#include <vector>

namespace greeter {

  class GlibDispatch {
  public:
    explicit GlibDispatch(GMainContext* context) : m_context(context), m_owned(g_main_context_acquire(context)) {}
    ~GlibDispatch() {
      if (m_owned)
        g_main_context_release(m_context);
    }
    GlibDispatch(const GlibDispatch&) = delete;
    GlibDispatch& operator=(const GlibDispatch&) = delete;

    void prepare(std::vector<pollfd>& pollFds, int& timeout) {
      if (!m_owned)
        return;
      g_main_context_prepare(m_context, &m_priority);
      int count;
      int glibTimeout;
      while (
          (count =
               g_main_context_query(m_context, m_priority, &glibTimeout, m_fds.data(), static_cast<int>(m_fds.size())))
          > static_cast<int>(m_fds.size()))
        m_fds.resize(count);
      m_fds.resize(count);
      if (glibTimeout >= 0)
        timeout = timeout < 0 ? glibTimeout : std::min(timeout, glibTimeout);
      m_offset = pollFds.size();
      for (const auto& fd : m_fds)
        pollFds.push_back({.fd = fd.fd, .events = static_cast<short>(fd.events), .revents = 0});
    }

    void dispatch(const std::vector<pollfd>& pollFds, bool hasEvents) {
      if (!m_owned)
        return;
      for (std::size_t i = 0; i < m_fds.size(); ++i)
        m_fds[i].revents = hasEvents ? static_cast<gushort>(pollFds[m_offset + i].revents) : 0;
      if (g_main_context_check(m_context, m_priority, m_fds.data(), static_cast<int>(m_fds.size())))
        g_main_context_dispatch(m_context);
    }

  private:
    GMainContext* m_context;
    bool m_owned;
    int m_priority = 0;
    std::size_t m_offset = 0;
    std::vector<GPollFD> m_fds;
  };

} // namespace greeter
