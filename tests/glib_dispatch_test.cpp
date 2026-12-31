#include "greeter/glib_dispatch.h"

#include <cstdlib>
#include <glib-unix.h>
#include <unistd.h>

int main() {
  auto* context = g_main_context_new();
  int pipes[2][2];
  int count = 0;
  for (auto& ends : pipes) {
    if (pipe(ends) != 0 || write(ends[1], "x", 1) != 1)
      return 1;
    auto* source = g_unix_fd_source_new(ends[0], G_IO_IN);
    g_source_set_callback(
        source, G_SOURCE_FUNC(+[](gint, GIOCondition, gpointer data) -> gboolean {
          ++*static_cast<int*>(data);
          return G_SOURCE_REMOVE;
        }),
        &count, nullptr
    );
    g_source_attach(source, context);
    g_source_unref(source);
  }
  auto* timer = g_timeout_source_new(30);
  g_source_set_callback(
      timer,
      [](gpointer data) -> gboolean {
        ++*static_cast<int*>(data);
        return G_SOURCE_REMOVE;
      },
      &count, nullptr
  );
  g_source_attach(timer, context);
  g_source_unref(timer);
  {
    greeter::GlibDispatch dispatch(context);
    for (int i = 0; count < 3 && i < 10; ++i) {
      int timeout = 100;
      std::vector<pollfd> fds;
      dispatch.prepare(fds, timeout);
      dispatch.dispatch(fds, poll(fds.data(), fds.size(), timeout) > 0);
    }
    int timeout = -1;
    std::vector<pollfd> fds;
    dispatch.prepare(fds, timeout);
    if (timeout != -1 || poll(fds.data(), fds.size(), 0) != 0)
      return 1;
  }
  for (auto& ends : pipes) {
    close(ends[0]);
    close(ends[1]);
  }
  g_main_context_unref(context);
  return count == 3 ? EXIT_SUCCESS : EXIT_FAILURE;
}
