#include "core/input/key_modifiers.h"
#include "greeter/greeter.h"
#include "greeter/greeter_surface.h"
#include "greeter/greeter_window.h"
#include "render/scene/input_area.h"
#include "ui/controls/button.h"
#include "ui/controls/input.h"
#include "ui/controls/label.h"
#include "wayland/wayland_client.h"

#include <algorithm>
#include <atomic>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <fstream>
#include <map>
#include <poll.h>
#include <pwd.h>
#include <stdexcept>
#include <string_view>
#include <unistd.h>
#include <wayland-client.h>
#include <xkbcommon/xkbcommon-keysyms.h>

namespace {
  std::atomic<bool> shutdownRequested{false};
  GreeterSurface* surface = nullptr;
  std::map<GreeterViewId, std::pair<GreeterSurface*, GreeterWindow*>> views;
  WaylandSeat::PointerEventCallback pointerEvent;

  constexpr std::string_view wifiGuard =
      "Wi-Fi password entry closed. Choose the login field or press Tab or Escape to continue.";

  InputArea* focused(Node& root) {
    if (auto* area = dynamic_cast<InputArea*>(&root); area && area->focused())
      return area;
    for (const auto& child : root.children())
      if (auto* area = focused(*child))
        return area;
    return nullptr;
  }

  void outputCommand(WaylandClient& client, char request) {
    const auto* fdText = std::getenv("NOCTALIA_TEST_CONTROL_FD");
    if (!fdText)
      throw std::runtime_error("missing isolated output fixture");
    const int fd = std::atoi(fdText);
    char response = 0;
    pollfd source{fd, POLLIN, 0};
    if (write(fd, &request, 1) != 1
        || poll(&source, 1, 15000) != 1
        || read(fd, &response, 1) != 1
        || response != request
        || wl_display_roundtrip(client.display()) < 0)
      throw std::runtime_error("output fixture synchronization failed");
  }

  void wakePower(Greeter& greeter, WaylandClient& client) {
    const auto* logPath = std::getenv("NOCTALIA_GREETER_TEST_POWER_LOG");
    if (!logPath)
      throw std::runtime_error("missing isolated wake fixture");
    const auto command = [&](char request) { outputCommand(client, request); };
    const auto actions = [&] {
      std::ifstream log(logPath);
      return std::string(std::istreambuf_iterator<char>(log), {});
    };
    InputArea* power = nullptr;
    if (surface) {
      for (const auto& node : surface->sceneRoot()->children())
        if (auto* button = dynamic_cast<Button*>(node.get()); button
            && button->visible()
            && button->zIndex() == 8
            && button->width() == 36
            && (!power || button->x() > power->parent()->x()))
          power = button->inputArea();
    }
    if (!power)
      throw std::runtime_error("direct power control was not rendered");
    for (int i = 0; i < 16 && !power->focused(); ++i)
      greeter.onKeyboardEvent(XKB_KEY_Tab, 0, KeyMod::Shift, true, false);
    if (!power->focused())
      throw std::runtime_error("could not focus the shutdown button");
    for (const char event : {'k', 'p', 't'}) {
      std::ofstream(logPath, std::ios::trunc).close();
      command('W');
      if (event == 'p')
        command('m');
      command(event);
      if (!actions().empty())
        throw std::runtime_error(std::string("waking input ran a power action: ") + event);
      command('A');
      g_usleep(110000);
      command(event);
      if (actions() != "poweroff\n")
        throw std::runtime_error(std::string("deliberate input did not run only poweroff: ") + event);
    }
    command('X');
    std::puts("wake input: key, pointer and touch passed");
  }

  Node* visibleText(Node& root, std::string_view text) {
    if (!root.visible())
      return nullptr;
    if (auto* label = dynamic_cast<Label*>(&root); label && label->text() == text)
      return label;
    for (const auto& child : root.children())
      if (auto* match = visibleText(*child, text))
        return match;
    return nullptr;
  }

  Button* wifiRow(std::string_view text) {
    for (auto* node = visibleText(*surface->sceneRoot(), text); node; node = node->parent())
      if (auto* button = dynamic_cast<Button*>(node))
        return button;
    return nullptr;
  }

  bool waitFor(auto predicate) {
    const auto deadline = g_get_monotonic_time() + 12 * G_TIME_SPAN_SECOND;
    do {
      g_main_context_iteration(nullptr, FALSE);
      const auto* window = views.at(surface->viewId()).second;
      surface->prepareFrame(window->width(), window->height(), true);
      if (predicate())
        return true;
      g_usleep(2000);
    } while (g_get_monotonic_time() < deadline);
    return false;
  }

  void wifiRows(Greeter& greeter) {
    const auto key = [&](std::uint32_t sym, std::uint32_t mods = 0) {
      greeter.onKeyboardEvent(sym, 0, mods, true, false);
      greeter.onKeyboardEvent(sym, 0, mods, false, false);
    };
    const auto step = [](const char* text) {
      std::puts(text);
      std::fflush(stdout);
    };
    const auto top = [](Button* button) {
      float x, y;
      Node::absolutePosition(button, x, y);
      return y;
    };
    const auto position = [](Button* button, float& x, float& y) {
      Node::absolutePosition(button, x, y);
      x += button->width() / 2;
      y += button->height() / 2;
    };
    key(XKB_KEY_Tab, KeyMod::Shift);
    key(XKB_KEY_Return);
    key(XKB_KEY_Down);
    step("reorder Wi-Fi rows");
    if (!waitFor([&] {
          auto* secured = wifiRow("Test Wi-Fi");
          auto* open = wifiRow("Network");
          return secured && open && top(secured) < top(open);
        }))
      throw std::runtime_error("mock did not reorder Wi-Fi rows");
    key(XKB_KEY_Return);
    const auto prompt = [] { return visibleText(*surface->sceneRoot(), "Wi-Fi password"); };
    if (!prompt())
      throw std::runtime_error("keyboard selected a different AP after reorder");
    key(XKB_KEY_Escape);
    step("restore Wi-Fi rows");
    if (!waitFor([&] {
          auto* secured = wifiRow("Test Wi-Fi");
          auto* open = wifiRow("Network");
          return secured && open && top(open) < top(secured);
        }))
      throw std::runtime_error("mock did not restore Wi-Fi rows");
    float x, y;
    position(wifiRow("Test Wi-Fi"), x, y);
    surface->onPointerEvent(x, y, BTN_LEFT, true);
    step("remove pressed Wi-Fi row");
    // Let the private-bus refresh finish before releasing the held row.
    const auto until = g_get_monotonic_time() + 300 * G_TIME_SPAN_MILLISECOND;
    do {
      g_main_context_iteration(nullptr, FALSE);
      g_usleep(2000);
    } while (g_get_monotonic_time() < until);
    if (!wifiRow("Test Wi-Fi"))
      throw std::runtime_error("Wi-Fi row changed under a pressed pointer");
    surface->onPointerEvent(x, y, BTN_LEFT, false);
    if (!waitFor([&] { return !wifiRow("Test Wi-Fi"); }) || prompt())
      throw std::runtime_error("disappeared AP opened a credential prompt");
    step("expand Wi-Fi rows");
    if (!waitFor([&] { return wifiRow("Test Wi-Fi") && wifiRow("Network"); }))
      throw std::runtime_error("mock did not expand Wi-Fi rows");
    position(wifiRow("Network"), x, y);
    for (int i = 0; i < 4; ++i)
      surface->onPointerAxis(x, y, 0, 0.25F);
    if (wifiRow("Network"))
      throw std::runtime_error("fractional scroll did not advance the Wi-Fi rows");
    key(XKB_KEY_Escape);
  }

  void wifiActivationKeys(Greeter& greeter) {
    const auto key = [&](std::uint32_t sym, std::uint32_t cp = 0, std::uint32_t mods = 0, bool repeat = false) {
      greeter.onKeyboardEvent(sym, cp, mods, true, false, repeat);
      if (!repeat)
        greeter.onKeyboardEvent(sym, cp, mods, false, false);
    };
    key(XKB_KEY_Tab, 0, KeyMod::Shift);
    key(XKB_KEY_space, ' ');
    if (!wifiRow("Network"))
      throw std::runtime_error("Space did not open the Wi-Fi menu");
    key(XKB_KEY_space, ' ', 0, true);
    if (visibleText(*surface->sceneRoot(), "Join"))
      throw std::runtime_error("held Space activated the highlighted network");
    key(XKB_KEY_space, ' ');
    if (!visibleText(*surface->sceneRoot(), "Join"))
      throw std::runtime_error("deliberate Space did not open the warning");
    key(XKB_KEY_space, ' ', 0, true);
    if (!visibleText(*surface->sceneRoot(), "Join"))
      throw std::runtime_error("held Space confirmed the open network");
    key(XKB_KEY_Escape);
    key(XKB_KEY_Down);
    key(XKB_KEY_Return);
    key(XKB_KEY_space, ' ', 0, true);
    if (!visibleText(*surface->sceneRoot(), "•"))
      throw std::runtime_error("repeated Space did not type in the Wi-Fi password field");
    key(XKB_KEY_Escape);
    key(XKB_KEY_Escape);
  }

  void wifiInterruption(Greeter& greeter, WaylandClient& client, std::string_view mode) {
    const auto key = [&](std::uint32_t sym, std::uint32_t cp = 0, std::uint32_t mods = 0) {
      greeter.onKeyboardEvent(sym, cp, mods, true, false);
      greeter.onKeyboardEvent(sym, cp, mods, false, false);
    };
    const auto announce = [](const char* text) {
      std::puts(text);
      std::fflush(stdout);
    };
    const auto click = [](Button* button) {
      float x, y;
      Node::absolutePosition(button, x, y);
      x += button->width() / 2;
      y += button->height() / 2;
      surface->onPointerEvent(x, y, BTN_LEFT, true);
      surface->onPointerEvent(x, y, BTN_LEFT, false);
    };
    const auto loginInput = [](GreeterSurface& view) {
      for (const auto& node : view.sceneRoot()->children())
        if (auto* field = dynamic_cast<Input*>(node.get()); field && field->visible())
          return field;
      throw std::runtime_error("missing login input");
    };
    const auto* initialWindow = views.at(surface->viewId()).second;
    surface->prepareFrame(initialWindow->width(), initialWindow->height(), true);
    auto* input = loginInput(*surface);
    const auto position = [](const Node& node) {
      std::pair<float, float> point;
      Node::absolutePosition(&node, point.first, point.second);
      return point;
    };
    const auto beforeWarning = position(*input);
    const bool statusIcons = mode.ends_with("-icons");
    std::pair<float, float> narrowIdle;
    if (statusIcons) {
      surface->prepareFrame(640, 480, true);
      narrowIdle = position(*input);
      surface->prepareFrame(initialWindow->width(), initialWindow->height(), true);
    }
    const std::string_view first = mode.find("-new-") != mode.npos ? "First Wi-Fi" : "Network";
    const auto guarded = [] { return visibleText(*surface->sceneRoot(), wifiGuard); };
    const bool clickConfirmation = mode.find("-click") != mode.npos;
    const bool hotplug = mode.ends_with("-hotplug");
    const bool secondClick = mode.ends_with("-second");
    const bool twoOutputs = mode.ends_with("-multi") || hotplug || secondClick;
    GreeterSurface* other = twoOutputs ? views.rbegin()->second.first : nullptr;
    if (twoOutputs && (views.size() != 2 || other == surface))
      throw std::runtime_error("missing second greeter view");
    key(XKB_KEY_Tab, 0, KeyMod::Shift);
    key(XKB_KEY_Return);
    announce("prepare interruption fixture");
    const auto firstRowReady = [&] {
      auto* row = wifiRow(first);
      auto* target = wifiRow("Test Wi-Fi");
      if (!row || !target || (mode.find("-saved-") != mode.npos && !wifiRow("Open Wi-Fi")))
        return false;
      return row->y() < target->y();
    };
    if (!waitFor(firstRowReady))
      throw std::runtime_error("missing interruption fixture rows");
    if (mode.find("-mouse-") != mode.npos) {
      click(wifiRow("Test Wi-Fi"));
    } else {
      for (unsigned i = 0; i < 4 && focused(*surface->sceneRoot()) != wifiRow("Test Wi-Fi")->inputArea(); ++i)
        key(XKB_KEY_Down);
      key(XKB_KEY_Return);
    }
    if (!visibleText(*surface->sceneRoot(), "Wi-Fi password"))
      throw std::runtime_error("interruption fixture did not open password prompt");
    for (unsigned char c : std::string_view("sample"))
      key(c, c);
    if (hotplug) {
      const auto removed = surface->viewId();
      outputCommand(client, 'D');
      if (views.contains(removed) || views.size() != 1 || surface != other)
        throw std::runtime_error("prompt output was not removed");
      input = loginInput(*surface);
      const auto blocked = [&] {
        key('x', 'x');
        key(XKB_KEY_Return);
        if (!input->value().empty() || !guarded())
          throw std::runtime_error("Wi-Fi typing was not guarded after output loss");
      };
      blocked();
      outputCommand(client, 'H');
      const auto deadline = g_get_monotonic_time() + 10 * G_TIME_SPAN_SECOND;
      while (views.size() != 2 && g_get_monotonic_time() < deadline) {
        if (wl_display_roundtrip(client.display()) < 0)
          throw std::runtime_error("replacement output roundtrip failed");
      }
      if (views.size() != 2 || surface != other || !visibleText(*views.rbegin()->second.first->sceneRoot(), wifiGuard))
        throw std::runtime_error("replacement output did not display the input guard");
      blocked();
      outputCommand(client, 'X');
      other = nullptr;
    }
    const auto selection = mode.find("-mouse-") != mode.npos ? std::string_view{"-mouse-"} : "-keyboard-";
    const auto losses = mode.substr(mode.find(selection) + selection.size());
    const auto events = hotplug ? std::string_view{} : losses.substr(0, losses.find('-'));
    for (std::size_t i = 0; i < events.size(); ++i) {
      const char loss = events[i];
      std::printf("apply interruption event %zu\n", i);
      std::fflush(stdout);
      const auto wifiVisible = [] {
        for (const auto& node : surface->sceneRoot()->children())
          if (node->zIndex() == 8 && node->visible() && node->width() == 42)
            return true;
        return false;
      };
      if (!waitFor([&] {
            if (loss == 'l' || loss == 'w')
              return !wifiRow("Join");
            return wifiVisible() == (loss == 'j');
          }))
        throw std::runtime_error("mock did not apply interruption event");
      for (unsigned char c : std::string_view("word word word"))
        key(c, c);
      key(XKB_KEY_Return);
      if (!input->value().empty() || wifiRow("Join"))
        throw std::runtime_error("interrupted Wi-Fi typing reached an input or selected a network");
      if (!guarded())
        throw std::runtime_error("interrupted Wi-Fi typing was not guarded");
      if (other) {
        if (!visibleText(*other->sceneRoot(), wifiGuard))
          throw std::runtime_error("output without Wi-Fi did not display the input guard");
        other->onKeyEvent('x', 'x', 0, true, false, false);
        other->onKeyEvent(XKB_KEY_Return, 0, 0, true, false, false);
        for (const auto& node : other->sceneRoot()->children())
          if (const auto* field = dynamic_cast<const Input*>(node.get()); field && !field->value().empty())
            throw std::runtime_error("interrupted typing reached the output without Wi-Fi");
      }
      std::printf("interrupted typing finished %zu\n", i);
      std::fflush(stdout);
    }
    if (statusIcons) {
      surface->setBatteryStatus(greeter::BatteryStatus{68, greeter::BatteryState::Discharging});
      surface->prepareFrame(640, 480, true);
      if (position(*input) != narrowIdle)
        throw std::runtime_error("warning moved the narrow password field");
      surface->setCapsLockActive(true);
      surface->prepareFrame(640, 480, true);
      const auto* notice = guarded();
      const auto* caps = visibleText(*surface->sceneRoot(), "Caps Lock is on");
      if (!notice || !caps)
        throw std::runtime_error("missing Wi-Fi or Caps Lock notice");
      const auto [cx, cy] = position(*caps);
      const auto [wx, wy] = position(*notice);
      if (cy < 0
          || cy + caps->height() > 480
          || greeter::rectanglesOverlap(
              {cx, cy, caps->width(), caps->height(), true}, {wx, wy, notice->width(), notice->height(), true}, 0
          ))
        throw std::runtime_error("Caps Lock overlapped the Wi-Fi notice or left the screen");
      const auto iconArea = std::ranges::find_if(surface->sceneRoot()->children(), [](const auto& node) {
        return node->visible() && node->zIndex() == 8 && node->width() == 90;
      });
      if (!notice || iconArea == surface->sceneRoot()->children().end())
        throw std::runtime_error("missing warning or status icons at 640px");
      const auto [nx, ny] = position(*notice);
      const auto [ix, iy] = position(**iconArea);
      if (greeter::rectanglesOverlap(
              {nx, ny, notice->width(), notice->height(), true},
              {ix, iy, (*iconArea)->width(), (*iconArea)->height(), true}, 0
          )) {
        std::fprintf(
            stderr, "notice %.1f %.1f %.1f %.1f; icons %.1f %.1f %.1f %.1f\n", nx, ny, notice->width(),
            notice->height(), ix, iy, (*iconArea)->width(), (*iconArea)->height()
        );
        throw std::runtime_error("Wi-Fi warning overlapped the status icons");
      }
      surface->prepareFrame(initialWindow->width(), initialWindow->height(), true);
    }
    announce("waiting for login confirmation test");
    const auto* socket = std::getenv("GREETD_SOCK");
    if (!socket)
      throw std::runtime_error("missing fake greetd socket");
    const std::string confirmPath = std::string(socket) + ".confirm";
    if (!waitFor([&] { return std::ifstream(confirmPath).good(); }))
      throw std::runtime_error("login confirmation fixture did not respond");
    const auto withWarning = position(*input);
    auto* loginView = secondClick ? other : surface;
    input = loginInput(*loginView);
    if (clickConfirmation) {
      const bool drag = mode.ends_with("-release"), missing = mode.ends_with("-missing");
      auto [x, y] = position(*input);
      const auto fraction = drag || missing || secondClick ? .5F : static_cast<float>(mode.back() - '0') / 10;
      x += input->width() / 2;
      y += input->height() * fraction;
      auto& window = *views.at(loginView->viewId()).second;
      const auto pointer = [&](float px, float py, bool pressed) {
        pointerEvent(
            {.type = PointerEvent::Type::Button,
             .surface = window.wlSurface(),
             .sx = px,
             .sy = py,
             .button = BTN_LEFT,
             .pressed = pressed}
        );
      };
      pointer(x, y, true);
      if (focused(*loginView->sceneRoot()) != input->inputArea())
        throw std::runtime_error("confirmation press retargeted away from the login field");
      if (drag || missing) {
        auto* account = visibleText(*loginView->sceneRoot(), "noctalia-login-test");
        if (!account)
          throw std::runtime_error("missing account selector");
        const auto [ax, ay] = position(*account);
        const auto accountX = ax + account->width() / 2, accountY = ay + account->height() / 2;
        int releases = 0;
        InputArea* releaseProbe = nullptr;
        if (missing) {
          input->inputArea()->setOnPress([&](const auto& event) { releases += !event.pressed; });
          pointer(x, y, true);
          pointer(x, y, false);
          input->inputArea()->setOnPress({});
          if (releases != 1)
            throw std::runtime_error("ordinary click lost its release after the missing confirmation release");
          pointer(accountX, accountY, true);
        } else {
          for (const auto& node : loginView->sceneRoot()->children()) {
            if (auto* area = dynamic_cast<InputArea*>(node.get());
                area && area->visible() && area->focusable() && area->containsScenePoint(accountX, accountY)) {
              releaseProbe = area;
              area->setOnPress([&](const auto& event) { releases += !event.pressed; });
              break;
            }
          }
        }
        pointer(accountX, accountY, false);
        if (missing) {
          auto* search = focused(*loginView->sceneRoot());
          if (!search || !search->textInputClient() || search->textInputClient()->textInputState().hiddenText)
            throw std::runtime_error("ordinary click after missing release did not open account search");
          key(XKB_KEY_Escape);
          input = loginInput(*loginView);
        } else {
          if (!releaseProbe)
            throw std::runtime_error("missing account release probe");
          releaseProbe->setOnPress({});
          if (releases || !input->visible() || focused(*loginView->sceneRoot()) != input->inputArea())
            throw std::runtime_error("confirmation release reached the account control");
        }
      } else {
        pointer(x, y, false);
        for (int repeat = 0; repeat < 2; ++repeat) {
          pointer(x, y, true);
          pointer(x, y, false);
        }
      }
    } else {
      key(XKB_KEY_Tab);
    }
    if (visibleText(*surface->sceneRoot(), wifiGuard) || (other && visibleText(*other->sceneRoot(), wifiGuard)))
      throw std::runtime_error("an output kept the cleared input guard");
    if (statusIcons) {
      surface->prepareFrame(640, 480, true);
      if (position(*input) != narrowIdle)
        throw std::runtime_error("clearing the warning moved the narrow password field");
      surface->prepareFrame(initialWindow->width(), initialWindow->height(), true);
    }
    for (unsigned char c : std::string_view("synthetic-test-token"))
      key(c, c);
    if (input->value() != "synthetic-test-token"
        || !input->textInputState().hiddenText
        || focused(*loginView->sceneRoot()) != input->inputArea()
        || (secondClick && !loginInput(*surface)->value().empty()))
      throw std::runtime_error("confirmed typing did not reach only the masked login field");
    if (clickConfirmation && !secondClick && (position(*input) != withWarning || position(*input) != beforeWarning)) {
      const auto cleared = position(*input);
      std::fprintf(
          stderr, "password field y: before=%g warning=%g cleared=%g\n", beforeWarning.second, withWarning.second,
          cleared.second
      );
      throw std::runtime_error("Wi-Fi warning moved the password field");
    }
    key(XKB_KEY_Return);
  }

  void wifiLogin(Greeter& greeter, std::string_view mode) {
    const bool disconnect = mode.ends_with("disconnect");
    if (!surface)
      throw std::runtime_error("missing greeter view");
    const auto key = [&](std::uint32_t sym, std::uint32_t utf = 0, std::uint32_t mods = 0) {
      greeter.onKeyboardEvent(sym, utf, mods, true, false);
      greeter.onKeyboardEvent(sym, utf, mods, false, false);
    };
    Input* input = nullptr;
    for (const auto& node : surface->sceneRoot()->children())
      if (auto* field = dynamic_cast<Input*>(node.get()); field && field->visible())
        input = field;
    if (!input)
      throw std::runtime_error("missing login input");
    // Wi-Fi is the last focus stop in this fixture. Select the second AP, which requires a password.
    key(XKB_KEY_Tab, 0, KeyMod::Shift);
    greeter.onKeyboardEvent(XKB_KEY_Return, 0, 0, true, false);
    greeter.onKeyboardEvent(XKB_KEY_Return, 0, 0, true, false, true);
    greeter.onKeyboardEvent(XKB_KEY_Return, 0, 0, false, false);
    key(XKB_KEY_Escape);
    if (!input->inputArea()->focused())
      throw std::runtime_error("Wi-Fi Escape did not restore credential focus");
    key(XKB_KEY_s, 's');
    if (input->value() != "s")
      throw std::runtime_error("typing after Wi-Fi Escape missed the credential field");
    key(XKB_KEY_Tab, 0, KeyMod::Shift);
    key(XKB_KEY_Return);
    key(XKB_KEY_Down);
    key(XKB_KEY_Return);
    if (auto* area = focused(*surface->sceneRoot()); !area || area == input->inputArea())
      throw std::runtime_error("Wi-Fi password prompt did not take focus");
    for (const unsigned char c : std::string_view(disconnect ? "sample" : "new-test-pass"))
      key(c, c);
    if (mode == "wifi-mesh" || mode == "wifi-downgrade") {
      std::puts("replace Wi-Fi access point");
      std::fflush(stdout);
      // Wait for the refresh to replace the preferred AP before testing Join.
      const auto until = g_get_monotonic_time() + 300 * G_TIME_SPAN_MILLISECOND;
      do {
        g_main_context_iteration(nullptr, FALSE);
        surface->prepareFrame(1280, 800, true);
        g_usleep(2000);
      } while (g_get_monotonic_time() < until);
      if (mode == "wifi-mesh" && !visibleText(*surface->sceneRoot(), "Join"))
        throw std::runtime_error("stronger AP closed the Wi-Fi password prompt");
    }
    if (disconnect && mode != "wifi-disconnect") {
      std::puts("invalidate selected Wi-Fi network");
      std::fflush(stdout);
      if (!waitFor([&] {
            return visibleText(
                *surface->sceneRoot(),
                "Wi-Fi password entry closed. Choose the login field or press Tab or Escape to continue."
            );
          }))
        throw std::runtime_error("invalidated network left its password prompt open");
      if (mode == "wifi-ssid-disconnect") {
        key(XKB_KEY_Tab);
        key(XKB_KEY_Tab, 0, KeyMod::Shift);
        key(XKB_KEY_Return);
        auto* row = wifiRow("Other Wi-Fi");
        if (!row)
          throw std::runtime_error("replacement SSID missing");
        float x, y;
        Node::absolutePosition(row, x, y);
        x += row->width() / 2;
        y += row->height() / 2;
        surface->onPointerEvent(x, y, BTN_LEFT, true);
        surface->onPointerEvent(x, y, BTN_LEFT, false);
        if (!visibleText(*surface->sceneRoot(), "Wi-Fi password"))
          throw std::runtime_error("different SSID inherited the previous Wi-Fi password");
      }
    }
    if (disconnect) {
      std::puts("Wi-Fi password prompt ready for disconnect");
      std::fflush(stdout);
      bool present = true;
      const auto deadline = g_get_monotonic_time() + 12 * G_TIME_SPAN_SECOND;
      while (present && g_get_monotonic_time() < deadline) {
        g_main_context_iteration(nullptr, FALSE);
        surface->prepareFrame(1280, 800, true);
        present = false;
        for (const auto& node : surface->sceneRoot()->children())
          present = present || (node->zIndex() == 8 && node->visible() && node->width() == 42);
        g_usleep(2000);
      }
      if (present)
        throw std::runtime_error("mock NetworkManager did not disappear");
      greeter.onKeyboardEvent(XKB_KEY_Tab, 0, 0, true, false, true);
      key(XKB_KEY_x, 'x');
      if (input->value() != "s")
        throw std::runtime_error("Wi-Fi input reached the login field after disconnect");
      key(XKB_KEY_Return);
      key(XKB_KEY_Tab);
    } else {
      key(XKB_KEY_Return);
      if (mode == "wifi-downgrade" && !waitFor([] {
            return visibleText(
                *surface->sceneRoot(), "WPA3 is no longer available for this selection. Choose the network again."
            );
          }))
        throw std::runtime_error("SAE prompt could join after the strongest AP changed to PSK");
      key(XKB_KEY_Escape);
      if (mode == "wifi-downgrade")
        key(XKB_KEY_Escape);
    }
    for (const unsigned char c : std::string_view("ynthetic-test-token"))
      key(c, c);
    key(XKB_KEY_Return);
  }
} // namespace

extern "C" void __real__ZN13WaylandClient23setPointerEventCallbackESt8functionIFvRK12PointerEventEE(
    WaylandClient*, WaylandSeat::PointerEventCallback
);
extern "C" void __wrap__ZN13WaylandClient23setPointerEventCallbackESt8functionIFvRK12PointerEventEE(
    WaylandClient* client, WaylandSeat::PointerEventCallback callback
) {
  pointerEvent = callback;
  __real__ZN13WaylandClient23setPointerEventCallbackESt8functionIFvRK12PointerEventEE(client, std::move(callback));
}

extern "C" passwd* __real_getpwent();
extern "C" passwd* __wrap_getpwent() {
  if (!std::getenv("GREETER_LOGIN_TWO_ACCOUNTS"))
    return __real_getpwent();
  static char first[] = "noctalia-login-test", second[] = "noctalia-other-test", shell[] = "/bin/sh";
  static passwd accounts[] = {
      {first, nullptr, 60000, 60000, nullptr, nullptr, shell}, {second, nullptr, 60001, 60001, nullptr, nullptr, shell}
  };
  static std::size_t next = 0;
  return next < std::size(accounts) ? &accounts[next++] : nullptr;
}

extern "C" void __real__ZN14GreeterSurfaceD1Ev(GreeterSurface*);
extern "C" void __wrap__ZN14GreeterSurfaceD1Ev(GreeterSurface* view) {
  views.erase(view->viewId());
  surface = views.empty() ? nullptr : views.begin()->second.first;
  __real__ZN14GreeterSurfaceD1Ev(view);
}

extern "C" void __real__ZN14GreeterSurface9setWindowEP13GreeterWindow(GreeterSurface*, GreeterWindow*);
extern "C" void __wrap__ZN14GreeterSurface9setWindowEP13GreeterWindow(GreeterSurface* view, GreeterWindow* window) {
  views.emplace(view->viewId(), std::pair{view, window});
  surface = views.begin()->second.first;
  __real__ZN14GreeterSurface9setWindowEP13GreeterWindow(view, window);
}

// Run the production UI, socket handling, and event loop.
// Inject synthetic input through the same entry point as the Wayland keyboard.
int main() {
  std::signal(SIGTERM, [](int) { shutdownRequested = true; });
  try {
    WaylandClient client;
    if (!client.connect()) {
      return 1;
    }
    Greeter greeter;
    if (!greeter.initialize(client)) {
      return 1;
    }
    // Dispatch the initial configure and focus the password field before typing.
    for (int i = 0; i < 3; ++i) {
      if (wl_display_roundtrip(client.display()) < 0) {
        return 1;
      }
    }
    const std::string_view mode = std::getenv("GREETER_LOGIN_FIXTURE") ? std::getenv("GREETER_LOGIN_FIXTURE") : "";
    if (mode == "wake") {
      wakePower(greeter, client);
      return 0;
    }
    if (mode.starts_with("wifi")) {
      if (!surface || !pointerEvent)
        throw std::runtime_error("Wi-Fi fixture did not intercept the initial view and pointer callback");
      bool available = false;
      const auto deadline = g_get_monotonic_time() + 12 * G_TIME_SPAN_SECOND;
      while (!available && g_get_monotonic_time() < deadline) {
        g_main_context_iteration(nullptr, FALSE);
        if (surface) {
          surface->prepareFrame(1280, 800, true);
          for (const auto& node : surface->sceneRoot()->children())
            available = available || (node->zIndex() == 8 && node->visible() && node->width() == 42);
        }
        g_usleep(2000);
      }
      if (!available)
        throw std::runtime_error("mock Wi-Fi icon did not appear");
      if (mode.starts_with("wifi-interrupt-")) {
        wifiInterruption(greeter, client, mode);
      } else {
        if (mode == "wifi-rows")
          wifiRows(greeter);
        if (mode == "wifi-space")
          wifiActivationKeys(greeter);
        if (mode.starts_with("wifi-rescan")) {
          greeter.onKeyboardEvent(XKB_KEY_Tab, 0, KeyMod::Shift, true, false);
          greeter.onKeyboardEvent(XKB_KEY_Return, 0, 0, true, false);
          greeter.onKeyboardEvent(XKB_KEY_Down, 0, 0, true, false);
          if (mode == "wifi-rescan-grow") {
            greeter.onKeyboardEvent(XKB_KEY_Down, 0, 0, true, false);
            std::puts("hide Wi-Fi list with Rescan highlighted");
            std::fflush(stdout);
            if (!waitFor([] { return visibleText(*surface->sceneRoot(), "Wi-Fi is off."); }))
              throw std::runtime_error("mock did not hide the network list");
            std::puts("grow Wi-Fi list with Rescan highlighted");
            std::fflush(stdout);
            if (!waitFor([] { return wifiRow("Rescan") && wifiRow("10"); }))
              throw std::runtime_error("mock did not grow the network list");
          } else {
            std::puts("remove highlighted Wi-Fi network");
            std::fflush(stdout);
            if (!waitFor([] { return wifiRow("Rescan") && !wifiRow("Test Wi-Fi"); }))
              throw std::runtime_error("mock did not remove the highlighted network");
          }
          greeter.onKeyboardEvent(XKB_KEY_Return, 0, 0, true, false);
          if (!waitFor([] {
                return visibleText(*surface->sceneRoot(), "Couldn't scan for networks. Try again later.");
              }))
            throw std::runtime_error("Enter did not activate Rescan after the AP vanished");
          return 0;
        }
        wifiLogin(greeter, mode);
      }
    } else if (mode != "resume") {
      for (const char ch : "synthetic-test-token") {
        if (ch != '\0') {
          const auto key = static_cast<std::uint32_t>(ch);
          greeter.onKeyboardEvent(key, key, 0, true, false);
          greeter.onKeyboardEvent(key, key, 0, false, false);
        }
      }
      greeter.onKeyboardEvent(XKB_KEY_Return, 0, 0, true, false);
    }
    const int result = greeter.run(client, shutdownRequested);
    if (result == 0 && !shutdownRequested) {
      std::puts(mode == "resume" ? "resume: greeter exited cleanly" : "login flow: session handoff completed");
    }
    return result;
  } catch (const std::exception& error) {
    std::fprintf(stderr, "login flow: %s\n", error.what());
    return 1;
  }
}
